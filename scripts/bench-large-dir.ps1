# RenameHub large-directory read-only benchmark and synthetic execution benchmark.
#
# Compatible with Windows PowerShell 5.1 (ASCII-only source on purpose).
#
# Safety contract:
#   * RENAME_BENCH_ROOT (or -BenchRoot) is treated as STRICTLY READ-ONLY. This
#     script never writes, renames, moves, copies or deletes anything below it.
#     It only lists directories, reads file attributes/sizes and calls the
#     read-only Hub endpoints /api/v1/fs/list, /api/v1/fs/scan and
#     /api/v1/preview with paths that are verified to be under that root.
#   * Rename/copy/undo execution is performed ONLY inside a synthetic temp
#     directory (never under the bench root). The synthetic root is checked to
#     be outside the bench root before anything is created.
#   * The local Hub session token is read from the served page meta tag in
#     memory and is never written to logs, reports or the repository.
#   * No file names below the bench root are recorded; only aggregate counts,
#     bytes, timings and sample directory relative paths.
#
# Usage:
#   $env:RENAME_BENCH_ROOT = '<absolute path to the read-only benchmark root>'
#   powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\bench-large-dir.ps1
#
#   # faster smoke run (smaller caps, fewer synthetic files)
#   powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\bench-large-dir.ps1 -Quick
#
#   # large preview scale (100k paths) + async cancel test; use a short
#   # -SyntheticRoot so the 100k-path request stays under the Hub's 8 MiB limit
#   powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\bench-large-dir.ps1 `
#     -BenchRoot <read-only-root> -SkipReadOnly -SyntheticCounts '1000,10000' `
#     -ScalePreviewCounts '100000' -CancelTestCount 10000 -SyntheticRoot <short-temp-dir>
#
#   # round 3: paged/first-batch preview, cancel summary, CLI preview, 1M path stress
#   powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\bench-large-dir.ps1 `
#     -BenchRoot <read-only-root> -SkipReadOnly -SkipSynthetic -SyntheticCounts '' `
#     -ScalePreviewCounts '10000,100000' -ScaleLayout single `
#     -ScaleFirstBatchSize 300 -ScalePreviewPageSize 5000 `
#     -ScaleCliPreview -CancelTestCounts '10000,100000' -CancelFullCompare `
#     -ScalePathStress -PathStressCount 1000000 -SyntheticRoot C:\rhb-r3 `
#     -OutDir artifacts\bench\<timestamp>-scale-r3 -NoLatest
#
#   -ScaleLayout single|multi selects a flat directory or -ScaleMultiDirs
#   subdirectories (the file count must be divisible by the directory count).
#   -ScalePreviewCounts uses the paged preview protocol: the first request asks
#   for offset=0&limit=<ScaleFirstBatchSize>, later requests continue with
#   offset/limit pages of <ScalePreviewPageSize>; path lists larger than
#   -ScaleBatchSize paths are sent as separate batches because the Hub rejects
#   request bodies above 8 MiB. -ScalePathStress builds a synthetic list of
#   non-existent paths (no files created) to measure 1M-path parse/plan memory
#   and the batching needed to stay under the 8 MiB body limit.
#
# Outputs:
#   artifacts/bench/<yyyyMMdd-HHmmss>/benchmark.json
#   artifacts/bench/<yyyyMMdd-HHmmss>/benchmark.md
#   artifacts/bench/latest.json, artifacts/bench/latest.md (copy of the run)

[CmdletBinding()]
param(
  [string]$BenchRoot = $env:RENAME_BENCH_ROOT,
  [string]$OutDir = "",
  [string]$HubExe = "",
  [string]$WebRoot = "",
  [int]$ShallowDepth = 3,
  [int]$ShallowCap = 0,
  [int]$ShallowTimeBudgetSec = 0,
  [int]$ProbeCap = 20000,
  [int]$ProbeTimeBudgetSec = 60,
  [int]$SampleCap = 10000,
  [int]$SampleTimeBudgetSec = 45,
  [int]$HubScanLimit = 5000,
  [string]$SampleDirs = "",
  [string]$SyntheticCounts = "1000,10000",
  [int]$PreviewSampleMax = 1000,
  [int]$SyntheticPhaseTimeoutSec = 600,
  [string]$ScalePreviewCounts = "",
  [int]$CancelTestCount = 0,
  [int]$CancelDelayMs = 500,
  [int]$CancelTimeoutSec = 60,
  [string]$SyntheticRoot = "",
  [switch]$SkipHub,
  [switch]$SkipReadOnly,
  [switch]$SkipSynthetic,
  [switch]$SkipFullProbe,
  [switch]$SkipCopy,
  [switch]$Quick,
  [switch]$KeepSynthetic,
  [switch]$NoLatest,
  [string]$ScaleLayout = "single",
  [int]$ScaleMultiDirs = 50,
  [int]$ScaleBatchSize = 100000,
  [int]$ScaleFirstBatchSize = 300,
  [int]$ScalePreviewPageSize = 5000,
  [int]$ScaleScanLimit = 20000,
  [switch]$ScaleCliPreview,
  [string]$CancelTestCounts = "",
  [switch]$CancelFullCompare,
  [switch]$ScalePathStress,
  [int]$PathStressCount = 1000000,
  [string]$PathStressRoot = ""
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"

$script:RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$script:Stamp = Get-Date -Format "yyyyMMdd-HHmmss"
$script:BenchPrefix = $null
$script:RunRoot = $null
$script:SynthRoot = $null
$script:HubBase = $null
$script:HubHeaders = $null
$script:HubToken = $null
$script:HubProcess = $null
$script:HubProcessId = 0
$script:HubAlive = $false
$script:HubDataDir = $null
$script:HubStdOut = $null
$script:HubStdErr = $null
$script:WsPoller = $null
$script:WsStopFile = $null
$script:WsFile = $null
$script:WsSamples = @()
$script:PhaseRecords = New-Object System.Collections.Generic.List[object]
$script:Errors = New-Object System.Collections.Generic.List[string]
$script:Warnings = New-Object System.Collections.Generic.List[string]
$script:Invariant = [System.Globalization.CultureInfo]::InvariantCulture

function Write-Step {
  param([string]$Message)
  Write-Host ""
  Write-Host ("== " + $Message + " ==") -ForegroundColor Cyan
}

function Write-Utf8NoBom {
  param([string]$Path, [string]$Text)
  $dir = Split-Path -Parent $Path
  if ($dir -and -not (Test-Path -LiteralPath $dir)) {
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
  }
  [System.IO.File]::WriteAllText($Path, $Text, (New-Object System.Text.UTF8Encoding($false)))
}

function Fmt-Number {
  param([double]$Value, [int]$Digits = 1)
  return $Value.ToString(("F" + $Digits), $script:Invariant)
}

function Fmt-Bytes {
  param([double]$Bytes)
  if ($Bytes -ge 1GB) { return (Fmt-Number ($Bytes / 1GB) 2) + " GiB" }
  if ($Bytes -ge 1MB) { return (Fmt-Number ($Bytes / 1MB) 2) + " MiB" }
  if ($Bytes -ge 1KB) { return (Fmt-Number ($Bytes / 1KB) 1) + " KiB" }
  return (Fmt-Number $Bytes 0) + " B"
}

function ConvertTo-JsonString {
  param([string]$Value)
  if ($null -eq $Value) { return '""' }
  $sb = New-Object System.Text.StringBuilder
  [void]$sb.Append('"')
  foreach ($ch in $Value.ToCharArray()) {
    $code = [int]$ch
    if ($code -eq 34) { [void]$sb.Append('\"') }
    elseif ($code -eq 92) { [void]$sb.Append('\\') }
    elseif ($code -eq 8) { [void]$sb.Append('\b') }
    elseif ($code -eq 12) { [void]$sb.Append('\f') }
    elseif ($code -eq 10) { [void]$sb.Append('\n') }
    elseif ($code -eq 13) { [void]$sb.Append('\r') }
    elseif ($code -eq 9) { [void]$sb.Append('\t') }
    elseif ($code -lt 32) { [void]$sb.Append(('\u{0:x4}' -f $code)) }
    else { [void]$sb.Append($ch) }
  }
  [void]$sb.Append('"')
  return $sb.ToString()
}

function Get-FileSha256 {
  param([string]$Path)
  try {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    $stream = [System.IO.File]::OpenRead($Path)
    try { $hash = $sha.ComputeHash($stream) } finally { $stream.Dispose(); $sha.Dispose() }
    return (([BitConverter]::ToString($hash)) -replace "-", "").ToLowerInvariant()
  } catch {
    return $null
  }
}

function Test-PathUnderRoot {
  param([string]$Path, [string]$Root)
  if (-not $Path -or -not $Root) { return $false }
  try {
    $full = [System.IO.Path]::GetFullPath($Path)
    $rootFull = [System.IO.Path]::GetFullPath($Root)
  } catch {
    return $false
  }
  $prefix = if ($rootFull.EndsWith('\')) { $rootFull } else { $rootFull + '\' }
  return ($full.StartsWith($prefix, [System.StringComparison]::OrdinalIgnoreCase) -or
          $full.Equals($rootFull.TrimEnd('\'), [System.StringComparison]::OrdinalIgnoreCase))
}

function Get-RelativeToRoot {
  param([string]$Path, [string]$Root)
  $prefix = if ($Root.EndsWith('\')) { $Root } else { $Root + '\' }
  if ($Path.Length -gt $prefix.Length -and
      $Path.StartsWith($prefix, [System.StringComparison]::OrdinalIgnoreCase)) {
    return $Path.Substring($prefix.Length)
  }
  return $Path
}

function Assert-BenchReadPath {
  param([string]$Path)
  if (-not (Test-PathUnderRoot $Path $script:BenchRoot)) {
    throw ("refusing to access a path outside the read-only bench root: " + $Path)
  }
}

function Assert-SyntheticPath {
  param([string]$Path)
  if (-not $script:SynthRoot -or -not (Test-PathUnderRoot $Path $script:SynthRoot)) {
    throw ("refusing to execute against a path outside the synthetic root: " + $Path)
  }
}

function Get-DirEntriesSafe {
  param([string]$Path)
  try {
    $entries = [System.IO.Directory]::GetFileSystemEntries($Path)
    return [pscustomobject]@{ ok = $true; entries = @($entries); error = $null }
  } catch {
    return [pscustomobject]@{ ok = $false; entries = @(); error = $_.Exception.Message }
  }
}

function Get-ProcessMetrics {
  param([int]$ProcessId)
  $p = Get-Process -Id $ProcessId -ErrorAction SilentlyContinue
  if (-not $p) { return $null }
  return [ordered]@{
    working_set_bytes = [long]$p.WorkingSet64
    peak_working_set_bytes = [long]$p.PeakWorkingSet64
    private_bytes = [long]$p.PrivateMemorySize64
  }
}

function Add-Throughput {
  param([System.Collections.IDictionary]$Record, [long]$Files, [long]$Directories, [long]$Bytes, [long]$ElapsedMs)
  $sec = if ($ElapsedMs -gt 0) { $ElapsedMs / 1000.0 } else { 0.001 }
  $Record["elapsed_s"] = [math]::Round($sec, 3)
  $Record["files_per_sec"] = [math]::Round($Files / $sec, 1)
  $Record["entries_per_sec"] = [math]::Round(($Files + $Directories) / $sec, 1)
  $Record["logical_mb_per_sec"] = [math]::Round(($Bytes / 1MB) / $sec, 1)
}

function Measure-DirectListing {
  param([string]$Path)
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  $r = Get-DirEntriesSafe $Path
  $files = 0; $dirs = 0; $bytes = [long]0; $errors = 0
  if ($r.ok) {
    foreach ($p in $r.entries) {
      try { $attr = [System.IO.File]::GetAttributes($p) } catch { $errors++; continue }
      if (($attr -band [System.IO.FileAttributes]::Directory) -ne 0) {
        $dirs++
      } else {
        $files++
        try { $bytes += [System.IO.FileInfo]::new($p).Length } catch { $errors++ }
      }
    }
  } else {
    $errors++
  }
  $sw.Stop()
  $record = [ordered]@{
    operation = "direct_listing"
    path = $Path
    entries = ($files + $dirs)
    files = $files
    directories = $dirs
    bytes = $bytes
    errors = $errors
    elapsed_ms = [long]$sw.ElapsedMilliseconds
  }
  Add-Throughput -Record $record -Files $files -Directories $dirs -Bytes $bytes -ElapsedMs $record["elapsed_ms"]
  return $record
}

function Measure-ShallowTree {
  param([string]$Root, [int]$MaxDepth, [int]$Cap = 0, [int]$TimeBudgetSec = 0)
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  $byDepth = @{}
  for ($i = 1; $i -le $MaxDepth; $i++) {
    $byDepth[$i] = [ordered]@{ depth = $i; entries = 0; files = 0; directories = 0; bytes = [long]0 }
  }
  $files = 0; $dirs = 0; $bytes = [long]0; $errors = 0
  $capped = $false; $capReason = ""
  $counter = 0
  $stack = New-Object System.Collections.Generic.Stack[object]
  $stack.Push([pscustomobject]@{ path = $Root; depth = 1 })
  while ($stack.Count -gt 0) {
    if ($TimeBudgetSec -gt 0 -and $sw.Elapsed.TotalSeconds -ge $TimeBudgetSec) {
      $capped = $true; $capReason = "time_budget"; break
    }
    $item = $stack.Pop()
    $d = [int]$item.depth
    $r = Get-DirEntriesSafe $item.path
    if (-not $r.ok) { $errors++; continue }
    foreach ($p in $r.entries) {
      $counter++
      if (($counter % 256) -eq 0 -and $TimeBudgetSec -gt 0 -and
          $sw.Elapsed.TotalSeconds -ge $TimeBudgetSec) {
        $capped = $true; $capReason = "time_budget"; break
      }
      try { $attr = [System.IO.File]::GetAttributes($p) } catch { $errors++; continue }
      $isDir = (($attr -band [System.IO.FileAttributes]::Directory) -ne 0)
      if ($isDir) {
        $dirs++
        $byDepth[$d].directories++
      } else {
        $files++
        $byDepth[$d].files++
        try {
          $len = [System.IO.FileInfo]::new($p).Length
          $bytes += $len
          $byDepth[$d].bytes += $len
        } catch { $errors++ }
      }
      $byDepth[$d].entries++
      if ($isDir -and $d -lt $MaxDepth -and
          (($attr -band [System.IO.FileAttributes]::ReparsePoint) -eq 0)) {
        $stack.Push([pscustomobject]@{ path = $p; depth = ($d + 1) })
      }
      if ($Cap -gt 0 -and ($files + $dirs) -ge $Cap) {
        $capped = $true; $capReason = "entry_cap"; break
      }
    }
    if ($capped) { break }
  }
  $sw.Stop()
  $depthRows = @()
  for ($i = 1; $i -le $MaxDepth; $i++) { $depthRows += $byDepth[$i] }
  $record = [ordered]@{
    operation = "shallow_tree"
    path = $Root
    max_depth = $MaxDepth
    entries = ($files + $dirs)
    files = $files
    directories = $dirs
    bytes = $bytes
    errors = $errors
    entry_cap = $Cap
    time_budget_s = $TimeBudgetSec
    capped = $capped
    cap_reason = $capReason
    elapsed_ms = [long]$sw.ElapsedMilliseconds
    by_depth = $depthRows
  }
  Add-Throughput -Record $record -Files $files -Directories $dirs -Bytes $bytes -ElapsedMs $record["elapsed_ms"]
  return $record
}

function Measure-RecursiveTree {
  param(
    [string]$Root,
    [int]$Cap,
    [int]$TimeBudgetSec,
    [int]$CollectPathsLimit = 0
  )
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  $files = 0; $dirs = 0; $bytes = [long]0; $errors = 0
  $capped = $false; $reason = ""
  $paths = New-Object System.Collections.Generic.List[string]
  $stack = New-Object System.Collections.Generic.Stack[string]
  $stack.Push($Root)
  $counter = 0
  while ($stack.Count -gt 0) {
    if ($TimeBudgetSec -gt 0 -and $sw.Elapsed.TotalSeconds -ge $TimeBudgetSec) {
      $capped = $true; $reason = "time_budget"; break
    }
    $dir = $stack.Pop()
    $r = Get-DirEntriesSafe $dir
    if (-not $r.ok) { $errors++; continue }
    foreach ($p in $r.entries) {
      $counter++
      if (($counter % 256) -eq 0 -and $TimeBudgetSec -gt 0 -and
          $sw.Elapsed.TotalSeconds -ge $TimeBudgetSec) {
        $capped = $true; $reason = "time_budget"; break
      }
      try { $attr = [System.IO.File]::GetAttributes($p) } catch { $errors++; continue }
      $isDir = (($attr -band [System.IO.FileAttributes]::Directory) -ne 0)
      if ($isDir) {
        $dirs++
        if (($attr -band [System.IO.FileAttributes]::ReparsePoint) -eq 0) {
          $stack.Push($p)
        }
      } else {
        $files++
        try { $bytes += [System.IO.FileInfo]::new($p).Length } catch { $errors++ }
        if ($CollectPathsLimit -gt 0 -and $paths.Count -lt $CollectPathsLimit) {
          $paths.Add($p)
        }
      }
      if ($Cap -gt 0 -and ($files + $dirs) -ge $Cap) {
        $capped = $true; $reason = "entry_cap"; break
      }
    }
    if ($capped) { break }
  }
  $sw.Stop()
  $record = [ordered]@{
    operation = "recursive_tree"
    path = $Root
    entry_cap = $Cap
    time_budget_s = $TimeBudgetSec
    entries = ($files + $dirs)
    files = $files
    directories = $dirs
    bytes = $bytes
    errors = $errors
    capped = $capped
    cap_reason = $reason
    elapsed_ms = [long]$sw.ElapsedMilliseconds
  }
  Add-Throughput -Record $record -Files $files -Directories $dirs -Bytes $bytes -ElapsedMs $record["elapsed_ms"]
  return [pscustomobject]@{ summary = $record; paths = $paths.ToArray() }
}

function Select-BenchSamples {
  param([string]$Root, [string[]]$Explicit)
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  $samples = New-Object System.Collections.Generic.List[object]
  if ($Explicit -and $Explicit.Count -gt 0) {
    foreach ($rel in $Explicit) {
      $full = [System.IO.Path]::GetFullPath((Join-Path $Root $rel))
      if (-not (Test-PathUnderRoot $full $Root)) {
        throw ("sample directory escapes the bench root: " + $rel)
      }
      if (-not (Test-Path -LiteralPath $full -PathType Container)) {
        throw ("sample directory does not exist: " + $rel)
      }
      $samples.Add([pscustomobject]@{
        full = $full
        relative_path = (Get-RelativeToRoot $full $Root)
        selected_by = "explicit"
      })
    }
    $sw.Stop()
    return [pscustomobject]@{ method = "explicit"; elapsed_ms = [long]$sw.ElapsedMilliseconds; samples = $samples.ToArray() }
  }
  $top = New-Object System.Collections.Generic.List[object]
  $rootEntries = Get-DirEntriesSafe $Root
  if ($rootEntries.ok) {
    foreach ($p in $rootEntries.entries) {
      try { $attr = [System.IO.File]::GetAttributes($p) } catch { continue }
      if (($attr -band [System.IO.FileAttributes]::Directory) -eq 0) { continue }
      if (($attr -band ([System.IO.FileAttributes]::Hidden -bor [System.IO.FileAttributes]::System)) -ne 0) { continue }
      $subs = New-Object System.Collections.Generic.List[object]
      $subEntries = Get-DirEntriesSafe $p
      if ($subEntries.ok) {
        foreach ($sp in $subEntries.entries) {
          try { $sa = [System.IO.File]::GetAttributes($sp) } catch { continue }
          if (($sa -band [System.IO.FileAttributes]::Directory) -eq 0) { continue }
          if (($sa -band ([System.IO.FileAttributes]::Hidden -bor [System.IO.FileAttributes]::System)) -ne 0) { continue }
          $direct = 0
          $cr = Get-DirEntriesSafe $sp
          if ($cr.ok) { $direct = @($cr.entries).Count }
          $subs.Add([pscustomobject]@{
            full = $sp
            name = [System.IO.Path]::GetFileName($sp)
            direct_children = $direct
          })
        }
      }
      $top.Add([pscustomobject]@{
        full = $p
        name = [System.IO.Path]::GetFileName($p)
        subs = $subs
      })
    }
  }
  $orderedTop = @($top | Sort-Object @{Expression = { $_.subs.Count }; Descending = $true },
                                   @{Expression = { $_.name }; Descending = $false } |
                  Select-Object -First 3)
  foreach ($t in $orderedTop) {
    if ($t.subs.Count -eq 0) {
      $samples.Add([pscustomobject]@{
        full = $t.full
        relative_path = (Get-RelativeToRoot $t.full $Root)
        selected_by = "only_business_dir"
      })
      continue
    }
    $sortedSubs = @($t.subs | Sort-Object name)
    $first = $sortedSubs[0]
    $maxSub = @($sortedSubs | Sort-Object @{Expression = { $_.direct_children }; Descending = $true },
                                         @{Expression = { $_.name }; Descending = $true } |
                Select-Object -First 1)[0]
    $samples.Add([pscustomobject]@{
      full = $first.full
      relative_path = (Get-RelativeToRoot $first.full $Root)
      selected_by = "first_subdir"
    })
    if ($maxSub.full -ne $first.full) {
      $samples.Add([pscustomobject]@{
        full = $maxSub.full
        relative_path = (Get-RelativeToRoot $maxSub.full $Root)
        selected_by = "most_direct_children"
      })
    }
  }
  $sw.Stop()
  return [pscustomobject]@{ method = "auto"; elapsed_ms = [long]$sw.ElapsedMilliseconds; samples = $samples.ToArray() }
}

function Get-PeakWsForRange {
  param([object[]]$Samples, [long]$StartMs, [long]$EndMs)
  if (-not $Samples -or $Samples.Count -eq 0) { return $null }
  $peak = $null
  foreach ($s in $Samples) {
    if ($s.ts -ge $StartMs -and $s.ts -le $EndMs) {
      if ($null -eq $peak -or $s.ws -gt $peak) { $peak = $s.ws }
    }
  }
  return $peak
}

function Set-PhaseMemory {
  param([System.Collections.IDictionary]$Phase, [object[]]$Samples)
  if ($Phase -and $Phase.Contains("started_utc_ms") -and $Phase.Contains("ended_utc_ms")) {
    $Phase["hub_ws_sampled_peak_bytes"] = Get-PeakWsForRange -Samples $Samples -StartMs $Phase["started_utc_ms"] -EndMs $Phase["ended_utc_ms"]
  }
}

function Start-WsPoller {
  param([int]$TargetPid, [string]$OutFile, [string]$StopFile)
  try {
    $job = Start-Job -ScriptBlock {
      param($targetPid, $outFile, $stopFile)
      $lines = New-Object System.Collections.Generic.List[string]
      while (-not (Test-Path -LiteralPath $stopFile)) {
        $p = Get-Process -Id $targetPid -ErrorAction SilentlyContinue
        if ($p) {
          $ts = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
          $lines.Add(("{0},{1}" -f $ts, $p.WorkingSet64))
        }
        Start-Sleep -Milliseconds 200
      }
      Set-Content -LiteralPath $outFile -Value $lines -Encoding ASCII
    } -ArgumentList $TargetPid, $OutFile, $StopFile
    return $job
  } catch {
    $script:Warnings.Add("memory poller could not start: " + $_.Exception.Message)
    return $null
  }
}

function Stop-WsPoller {
  if ($script:WsStopFile) {
    try { Set-Content -LiteralPath $script:WsStopFile -Value "stop" -Encoding ASCII } catch {}
  }
  if ($script:WsPoller) {
    try { Wait-Job -Job $script:WsPoller -Timeout 10 | Out-Null } catch {}
    try { Stop-Job -Job $script:WsPoller -ErrorAction SilentlyContinue } catch {}
    try { Remove-Job -Job $script:WsPoller -Force -ErrorAction SilentlyContinue } catch {}
    $script:WsPoller = $null
  }
  $samples = @()
  if ($script:WsFile -and (Test-Path -LiteralPath $script:WsFile)) {
    foreach ($line in (Get-Content -LiteralPath $script:WsFile -ErrorAction SilentlyContinue)) {
      if ($line -match '^(\d+),(\d+)$') {
        $samples += [pscustomobject]@{ ts = [long]$Matches[1]; ws = [long]$Matches[2] }
      }
    }
  }
  $script:WsSamples = @($samples)
}

function Invoke-HubRequest {
  param(
    [string]$Method,
    [string]$PathAndQuery,
    [byte[]]$Body = $null,
    [int]$TimeoutSec = 180
  )
  $result = [ordered]@{
    ok = $false
    http_status = $null
    http_ms = $null
    parse_ms = $null
    total_ms = $null
    response_bytes = $null
    json = $null
    error = $null
    timed_out = $false
  }
  $uri = $script:HubBase + $PathAndQuery
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  $resp = $null
  $err = $null
  try {
    if ($null -ne $Body) {
      $resp = Invoke-WebRequest -Uri $uri -Method $Method -Headers $script:HubHeaders `
        -Body $Body -ContentType "application/json; charset=utf-8" `
        -UseBasicParsing -TimeoutSec $TimeoutSec
    } else {
      $resp = Invoke-WebRequest -Uri $uri -Method $Method -Headers $script:HubHeaders `
        -UseBasicParsing -TimeoutSec $TimeoutSec
    }
  } catch {
    $err = $_.Exception.Message
    try {
      if ($_.Exception -is [System.Net.WebException] -and
          $_.Exception.Status -eq [System.Net.WebExceptionStatus]::Timeout) {
        $result["timed_out"] = $true
      }
    } catch {}
    if ($err -match "timed out|timeout|超时") { $result["timed_out"] = $true }
    if ($_.Exception.Response) {
      try { $err = "HTTP " + [int]$_.Exception.Response.StatusCode + ": " + $err } catch {}
    }
  }
  $sw.Stop()
  $httpMs = [long]$sw.ElapsedMilliseconds
  $result["http_ms"] = $httpMs
  if ($resp) {
    $result["http_status"] = [int]$resp.StatusCode
    $content = $resp.Content
    if ($null -ne $content) {
      $result["response_bytes"] = [System.Text.Encoding]::UTF8.GetByteCount($content)
    }
    $sw.Restart()
    $parsed = $null
    try { $parsed = $content | ConvertFrom-Json } catch { $result["error"] = "parse failed: " + $_.Exception.Message }
    $sw.Stop()
    $result["parse_ms"] = [long]$sw.ElapsedMilliseconds
    $result["total_ms"] = $httpMs + $result["parse_ms"]
    if ($null -ne $parsed) {
      $result["json"] = $parsed
      $okValue = $null
      try { $okValue = $parsed.ok } catch {}
      $result["ok"] = ($okValue -eq $true)
      if (-not $result["ok"] -and -not $result["error"]) {
        $result["error"] = "hub returned ok=false"
      }
    } elseif (-not $result["error"]) {
      $result["error"] = "empty response"
    }
  } else {
    $result["error"] = $err
  }
  return [pscustomobject]$result
}

function New-RuleSetJson {
  param([string]$Pattern)
  return ('[{"type":"strip_prefix","pattern":' + (ConvertTo-JsonString $Pattern) + '}]')
}

function New-PlanBody {
  param([string[]]$Paths, [string]$Pattern, [string]$OutputMode = "inplace", [string]$OutputDir = "", [switch]$Async)
  $parts = New-Object System.Collections.Generic.List[string]
  foreach ($p in $Paths) { $parts.Add((ConvertTo-JsonString $p)) }
  $body = '{"paths":[' + ($parts -join ",") + '],"rules":' + (New-RuleSetJson $Pattern)
  if ($OutputMode -and $OutputMode -ne "inplace") {
    $body += ',"output":{"mode":' + (ConvertTo-JsonString $OutputMode) +
             ',"dir":' + (ConvertTo-JsonString $OutputDir) + '}'
  }
  if ($Async) { $body += ',"async":true' }
  $body += '}'
  return $body
}

function Get-HubPhaseResult {
  param([string]$Name, [string]$Kind, [string]$TargetPath, [long]$StartMs, [long]$EndMs, [object]$Http)
  $phase = [ordered]@{
    name = $Name
    kind = $Kind
    target = $TargetPath
    started_utc_ms = $StartMs
    ended_utc_ms = $EndMs
    elapsed_ms = ($EndMs - $StartMs)
    http_ms = $Http.http_ms
    parse_ms = $Http.parse_ms
    total_ms = $Http.total_ms
    response_bytes = $Http.response_bytes
    ok = $Http.ok
    http_status = $Http.http_status
    error = $Http.error
    entry_count = $null
    files = $null
    directories = $null
    bytes = $null
    has_more = $null
  }
  if ($Http.ok -and $Http.json -and $Http.json.data) {
    $data = $Http.json.data
    if ($data.PSObject.Properties.Name -contains "entries") {
      $entries = @($data.entries)
      $phase["entry_count"] = $entries.Count
      $files = 0; $dirs = 0; $bytes = [long]0
      foreach ($e in $entries) {
        if ($e.is_directory) { $dirs++ } else { $files++; try { $bytes += [long]$e.size } catch {} }
      }
      $phase["files"] = $files
      $phase["directories"] = $dirs
      $phase["bytes"] = $bytes
    }
    if ($data.PSObject.Properties.Name -contains "has_more") {
      $phase["has_more"] = [bool]$data.has_more
    }
  }
  $phase["hub_memory_after"] = if ($script:HubAlive) { Get-ProcessMetrics $script:HubProcessId } else { $null }
  return $phase
}

function Invoke-HubGetPhase {
  param([string]$Name, [string]$Kind, [string]$QueryPath, [string]$TargetPath, [int]$TimeoutSec = 180)
  $startMs = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
  $res = Invoke-HubRequest -Method "GET" -PathAndQuery $QueryPath -TimeoutSec $TimeoutSec
  $endMs = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
  $phase = Get-HubPhaseResult -Name $Name -Kind $Kind -TargetPath $TargetPath -StartMs $startMs -EndMs $endMs -Http $res
  $script:PhaseRecords.Add($phase)
  return [pscustomobject]@{ phase = $phase; json = $res.json; ok = $res.ok; error = $res.error }
}

function Invoke-PreviewPhase {
  param([string]$Name, [string]$TargetLabel, [string[]]$Paths, [string]$Pattern, [int]$TimeoutSec = 300, [switch]$Synthetic)
  foreach ($p in $Paths) {
    if ($Synthetic) { Assert-SyntheticPath $p } else { Assert-BenchReadPath $p }
  }
  $buildSw = [System.Diagnostics.Stopwatch]::StartNew()
  $body = New-PlanBody -Paths $Paths -Pattern $Pattern
  $bytes = [System.Text.Encoding]::UTF8.GetBytes($body)
  $buildSw.Stop()
  $startMs = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
  $res = Invoke-HubRequest -Method "POST" -PathAndQuery "/api/v1/preview" -Body $bytes -TimeoutSec $TimeoutSec
  $endMs = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
  $phase = [ordered]@{
    name = $Name
    kind = "preview_plan"
    target = $TargetLabel
    item_count = $Paths.Count
    rule = 'strip_prefix: ' + $Pattern
    request_build_ms = [long]$buildSw.ElapsedMilliseconds
    request_bytes = $bytes.Length
    started_utc_ms = $startMs
    ended_utc_ms = $endMs
    elapsed_ms = ($EndMs - $startMs)
    http_ms = $res.http_ms
    parse_ms = $res.parse_ms
    total_ms = $res.total_ms
    response_bytes = $res.response_bytes
    ok = $res.ok
    http_status = $res.http_status
    error = $res.error
    timed_out = [bool]$res.timed_out
    summary = $null
    hub_memory_after = if ($script:HubAlive) { Get-ProcessMetrics $script:HubProcessId } else { $null }
  }
  if ($res.ok -and $res.json -and $res.json.data -and $res.json.data.summary) {
    $s = $res.json.data.summary
    $phase["summary"] = [ordered]@{
      ready = $s.ready
      conflict = $s.conflict
      error = $s.error
      unchanged = $s.unchanged
      skipped = $s.skipped
    }
  }
  $script:PhaseRecords.Add($phase)
  return [pscustomobject]@{ phase = $phase; json = $res.json; ok = $res.ok; error = $res.error }
}

function Invoke-HubRawRequest {
  # Raw HTTP helper for large responses (for example a 100k-item preview or a
  # cancel response that embeds every job item). It returns the UTF-8 body as a
  # string instead of running ConvertFrom-Json over tens of megabytes, which
  # is prohibitively slow in Windows PowerShell 5.1. Only small fields are
  # extracted by the callers.
  param(
    [string]$Method,
    [string]$PathAndQuery,
    [string]$BodyFile = "",
    [int]$TimeoutSec = 600
  )
  $result = [ordered]@{
    ok = $false
    http_status = $null
    wall_ms = $null
    response_bytes = 0
    text = $null
    error = $null
    timed_out = $false
  }
  $uri = $script:HubBase + $PathAndQuery
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  try {
    $request = [System.Net.HttpWebRequest]::Create($uri)
    $request.Method = $Method
    $request.Timeout = $TimeoutSec * 1000
    $request.ReadWriteTimeout = $TimeoutSec * 1000
    $request.Proxy = $null
    $request.ServicePoint.Expect100Continue = $false
    $request.Headers.Add("X-RH-Token", $script:HubToken)
    if ($BodyFile) {
      $bytes = [System.IO.File]::ReadAllBytes($BodyFile)
      $request.ContentType = "application/json; charset=utf-8"
      $request.ContentLength = $bytes.Length
      $stream = $request.GetRequestStream()
      $stream.Write($bytes, 0, $bytes.Length)
      $stream.Close()
    }
    $response = $request.GetResponse()
    $result["http_status"] = [int]$response.StatusCode
    $responseStream = $response.GetResponseStream()
    $memory = New-Object System.IO.MemoryStream
    $responseStream.CopyTo($memory)
    $responseStream.Close()
    $response.Close()
    $responseBytes = $memory.ToArray()
    $result["response_bytes"] = $responseBytes.Length
    $result["text"] = [System.Text.Encoding]::UTF8.GetString($responseBytes)
    $result["ok"] = $true
  } catch [System.Net.WebException] {
    $result["error"] = $_.Exception.Message
    try {
      if ($_.Exception.Response) {
        $result["http_status"] = [int]$_.Exception.Response.StatusCode
      }
    } catch {}
    if ($_.Exception.Status -eq [System.Net.WebExceptionStatus]::Timeout) {
      $result["timed_out"] = $true
    }
  } catch {
    $result["error"] = $_.Exception.Message
  }
  $sw.Stop()
  $result["wall_ms"] = [long]$sw.ElapsedMilliseconds
  return [pscustomobject]$result
}

function Get-JsonIntField {
  param([string]$Text, [string]$Name)
  if (-not $Text) { return $null }
  $match = [regex]::Match($Text, '"' + [regex]::Escape($Name) + '"\s*:\s*(\d+)')
  if ($match.Success) { return [int]$match.Groups[1].Value }
  return $null
}

function Get-SummaryIntField {
  param([string]$Text, [string]$Name)
  if (-not $Text) { return $null }
  $match = [regex]::Match($Text, '"summary"\s*:\s*\{[^}]*"' + [regex]::Escape($Name) + '"\s*:\s*(\d+)')
  if ($match.Success) { return [int]$match.Groups[1].Value }
  return $null
}

# ---------------------------------------------------------------------------
# Round 3 helpers: fast dataset generation/cleanup (Add-Type C# helper) and
# paged preview / cancel / CLI preview phases.
# ---------------------------------------------------------------------------

function Initialize-RhBenchFs {
  if ("RhBenchFs" -as [type]) { return }
  $source = @'
using System;
using System.IO;
using System.Threading.Tasks;
public static class RhBenchFs {
  public static long MakeFlat(string dir, int count, string prefix) {
    Directory.CreateDirectory(dir);
    var sw = System.Diagnostics.Stopwatch.StartNew();
    Parallel.For(0, count, new ParallelOptions { MaxDegreeOfParallelism = 8 }, i => {
      var name = prefix + (i + 1).ToString("D6") + "-item-" + (i + 1).ToString("D6") + ".txt";
      using (var fs = new FileStream(Path.Combine(dir, name), FileMode.CreateNew, FileAccess.Write, FileShare.None, 1, FileOptions.None)) { }
    });
    sw.Stop();
    return sw.ElapsedMilliseconds;
  }
  public static long MakeTree(string root, int dirs, int perDir, string prefix) {
    Directory.CreateDirectory(root);
    var sw = System.Diagnostics.Stopwatch.StartNew();
    Parallel.For(0, dirs, new ParallelOptions { MaxDegreeOfParallelism = 8 }, d => {
      var dir = Path.Combine(root, "d" + d.ToString("D3"));
      Directory.CreateDirectory(dir);
      for (int i = 0; i < perDir; i++) {
        int n = d * perDir + i + 1;
        var name = prefix + n.ToString("D6") + "-item-" + n.ToString("D6") + ".txt";
        using (var fs = new FileStream(Path.Combine(dir, name), FileMode.CreateNew, FileAccess.Write, FileShare.None, 1, FileOptions.None)) { }
      }
    });
    sw.Stop();
    return sw.ElapsedMilliseconds;
  }
  public static string[] Paths(string root) {
    var files = Directory.GetFiles(root);
    Array.Sort(files, StringComparer.Ordinal);
    return files;
  }
  public static string[] PathsTree(string root) {
    var list = new System.Collections.Generic.List<string>();
    var dirs = Directory.GetDirectories(root);
    Array.Sort(dirs, StringComparer.Ordinal);
    foreach (var d in dirs) {
      var files = Directory.GetFiles(d);
      Array.Sort(files, StringComparer.Ordinal);
      list.AddRange(files);
    }
    return list.ToArray();
  }
  public static long DelTree(string root) {
    if (!Directory.Exists(root)) { return 0; }
    var sw = System.Diagnostics.Stopwatch.StartNew();
    var dirs = Directory.GetDirectories(root);
    Parallel.ForEach(dirs, new ParallelOptions { MaxDegreeOfParallelism = 8 }, d => {
      foreach (var f in Directory.GetFiles(d)) { try { File.Delete(f); } catch {} }
      try { Directory.Delete(d); } catch {}
    });
    foreach (var f in Directory.GetFiles(root)) { try { File.Delete(f); } catch {} }
    try { Directory.Delete(root); } catch {}
    sw.Stop();
    return sw.ElapsedMilliseconds;
  }
  public static long WriteLines(string path, string[] lines) {
    var sw = System.Diagnostics.Stopwatch.StartNew();
    File.WriteAllLines(path, lines);
    sw.Stop();
    return sw.ElapsedMilliseconds;
  }
}
'@
  Add-Type -TypeDefinition $source -Language CSharp
}

function Get-FreeBytesForPath {
  param([string]$Path)
  try {
    $full = [System.IO.Path]::GetFullPath($Path)
    $root = [System.IO.Path]::GetPathRoot($full)
    $letter = $root.Substring(0, 1)
    return [long](Get-PSDrive -Name $letter -ErrorAction Stop).Free
  } catch { return $null }
}

function New-ScaleDataset {
  param([string]$Root, [int]$Count, [string]$Layout, [int]$MultiDirs)
  Initialize-RhBenchFs
  $freeBefore = Get-FreeBytesForPath $Root
  if ($Layout -eq "multi") {
    $dirs = $MultiDirs
    if ($dirs -lt 1) { $dirs = 50 }
    if ($dirs -gt $Count) { $dirs = $Count }
    if (($Count % $dirs) -ne 0) {
      $warnings.Add("multi layout requires count divisible by -ScaleMultiDirs; using one flat directory for " + $Count)
      $dirs = 1
    }
    if ($dirs -le 1) {
      $genMs = [RhBenchFs]::MakeFlat($Root, $Count, "")
      return [pscustomobject]@{ layout = "single"; dir = $Root; dirs = 1; per_dir = $Count; files = $Count; generate_ms = $genMs; free_before = $freeBefore; free_after = (Get-FreeBytesForPath $Root) }
    }
    $perDir = [int]($Count / $dirs)
    $genMs = [RhBenchFs]::MakeTree($Root, $dirs, $perDir, "")
    return [pscustomobject]@{ layout = "multi"; dir = $Root; dirs = $dirs; per_dir = $perDir; files = ($dirs * $perDir); generate_ms = $genMs; free_before = $freeBefore; free_after = (Get-FreeBytesForPath $Root) }
  }
  $genMs = [RhBenchFs]::MakeFlat($Root, $Count, "")
  return [pscustomobject]@{ layout = "single"; dir = $Root; dirs = 1; per_dir = $Count; files = $Count; generate_ms = $genMs; free_before = $freeBefore; free_after = (Get-FreeBytesForPath $Root) }
}

function Get-ScalePaths {
  param([string]$Root, [string]$Layout)
  Initialize-RhBenchFs
  if ($Layout -eq "multi") { return @([RhBenchFs]::PathsTree($Root)) }
  return @([RhBenchFs]::Paths($Root))
}

function Remove-ScaleDataset {
  param([string]$Root)
  Initialize-RhBenchFs
  if (-not (Test-Path -LiteralPath $Root)) { return 0 }
  return [RhBenchFs]::DelTree($Root)
}

function Format-Ms([object]$Value) {
  if ($null -eq $Value) { return "n/a" }
  return ([string]$Value) + " ms"
}

function Format-Summary($Summary) {
  if ($null -eq $Summary) { return "n/a" }
  $parts = @()
  foreach ($p in $Summary.Keys) { $parts += ([string]$p + "=" + [string]$Summary[$p]) }
  return ($parts -join ", ")
}

function Invoke-PagedPreview {
  # Round 3 preview protocol: batches of paths (to stay under the 8 MiB body
  # limit), each planned through offset/limit windows. The first request of the
  # whole run is the "first batch" (limit=ScaleFirstBatchSize); later requests
  # ask for pages of ScalePreviewPageSize. Responses are read raw so large
  # bodies are not parsed by PowerShell.
  param(
    [string]$Name, [string]$DatasetLabel, [string[]]$Paths, [string]$Pattern,
    [string]$Layout, [int]$BatchSize, [int]$FirstBatchSize, [int]$PageSize,
    [int]$TimeoutSec, [long]$GenerateMs = 0, [long]$DiskFreeBefore = 0,
    [long]$DiskFreeAfterGenerate = 0, [int]$DatasetDirs = 1
  )
  Initialize-RhBenchFs
  $totalPaths = $Paths.Count
  if ($BatchSize -lt 1) { $BatchSize = 100000 }
  $batchCount = [int][math]::Ceiling($totalPaths / $BatchSize)
  if ($batchCount -lt 1) { $batchCount = 1 }
  $firstBatchWall = $null; $firstBatchBytes = $null; $firstBatchBodyBytes = $null
  $firstBatchTotal = $null; $firstBatchHasMore = $null
  $totalResponseBytes = [long]0; $maxResponseBytes = [long]0; $requestCount = 0
  $sumReady = 0; $sumConflict = 0; $sumError = 0; $sumUnchanged = 0; $sumSkipped = 0
  $plannedTotal = 0
  $ok = $true; $errorText = $null
  $batches = @()
  $bodyFile = Join-Path $script:RunRoot ("preview-" + $Name.Replace(":", "_").Replace("/", "_") + ".body.json")
  $startMs = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
  $totalSw = [System.Diagnostics.Stopwatch]::StartNew()
  for ($b = 0; $b -lt $batchCount -and $ok; $b++) {
    $batchStart = $b * $BatchSize
    $batchLen = [math]::Min($BatchSize, $totalPaths - $batchStart)
    $batchPaths = New-Object string[] $batchLen
    [Array]::Copy($Paths, $batchStart, $batchPaths, 0, $batchLen)
    $buildSw = [System.Diagnostics.Stopwatch]::StartNew()
    $body = New-PlanBody -Paths $batchPaths -Pattern $Pattern
    [System.IO.File]::WriteAllText($bodyFile, $body, (New-Object System.Text.UTF8Encoding($false)))
    $buildSw.Stop()
    $bodyBytes = (Get-Item -LiteralPath $bodyFile).Length
    if ($bodyBytes -gt (8 * 1024 * 1024)) {
      $warnings.Add("preview batch " + $b + " for " + $Name + " is " + $bodyBytes + " bytes (> 8 MiB Hub payload limit)")
    }
    $batchRequests = 0; $batchResponseBytes = [long]0; $batchWallMs = 0
    $offset = 0
    $limit = $FirstBatchSize
    while ($offset -lt $batchLen) {
      $q = "/api/v1/preview?offset=" + $offset + "&limit=" + $limit
      $raw = Invoke-HubRawRequest -Method "POST" -PathAndQuery $q -BodyFile $bodyFile -TimeoutSec $TimeoutSec
      $requestCount++
      $batchRequests++
      if (-not $raw.ok) {
        $ok = $false
        $errorText = "batch " + $b + " offset " + $offset + ": " + $raw.error + " http=" + [string]$raw.http_status
        break
      }
      $batchWallMs += $raw.wall_ms
      $batchResponseBytes += $raw.response_bytes
      $totalResponseBytes += $raw.response_bytes
      if ($raw.response_bytes -gt $maxResponseBytes) { $maxResponseBytes = $raw.response_bytes }
      $planned = Get-JsonIntField -Text $raw.text -Name "planned"
      if ($null -eq $planned) { $planned = 0 }
      if ($requestCount -eq 1) {
        $firstBatchWall = $raw.wall_ms
        $firstBatchBytes = $raw.response_bytes
        $firstBatchBodyBytes = $bodyBytes
        $firstBatchTotal = Get-JsonIntField -Text $raw.text -Name "total"
        $firstBatchHasMore = if ($raw.text -match '"has_more"\s*:\s*true') { $true } else { $false }
      }
      $plannedTotal += $planned
      $sumReady += [int](Get-SummaryIntField -Text $raw.text -Name "ready")
      $sumConflict += [int](Get-SummaryIntField -Text $raw.text -Name "conflict")
      $sumError += [int](Get-SummaryIntField -Text $raw.text -Name "error")
      $sumUnchanged += [int](Get-SummaryIntField -Text $raw.text -Name "unchanged")
      $sumSkipped += [int](Get-SummaryIntField -Text $raw.text -Name "skipped")
      if ($planned -le 0) { break }
      $offset += $planned
      if ($offset -lt $batchLen) { $limit = $PageSize }
    }
    $batches += [ordered]@{
      index = $b
      paths = $batchLen
      request_bytes = $bodyBytes
      requests = $batchRequests
      wall_ms = $batchWallMs
      response_bytes = $batchResponseBytes
    }
  }
  $totalSw.Stop()
  $endMs = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
  $phase = [ordered]@{
    name = ("scale.preview:" + $Name)
    kind = "preview_paged"
    target = $DatasetLabel
    layout = $Layout
    dataset_dirs = $DatasetDirs
    item_count = $totalPaths
    rule = 'strip_prefix: ' + $Pattern
    generate_ms = $GenerateMs
    disk_free_before_bytes = $DiskFreeBefore
    disk_free_after_generate_bytes = $DiskFreeAfterGenerate
    batch_size = $BatchSize
    batches = $batchCount
    first_batch_size = $FirstBatchSize
    page_size = $PageSize
    first_batch_wall_ms = $firstBatchWall
    first_batch_response_bytes = $firstBatchBytes
    first_batch_body_bytes = $firstBatchBodyBytes
    first_batch_total = $firstBatchTotal
    first_batch_has_more = $firstBatchHasMore
    total_wall_ms = [long]$totalSw.ElapsedMilliseconds
    request_count = $requestCount
    planned_total = $plannedTotal
    response_bytes_total = $totalResponseBytes
    max_response_bytes = $maxResponseBytes
    summary = [ordered]@{ ready = $sumReady; conflict = $sumConflict; error = $sumError; unchanged = $sumUnchanged; skipped = $sumSkipped }
    ok = $ok
    error = $errorText
    started_utc_ms = $startMs
    ended_utc_ms = $endMs
    batch_details = $batches
    hub_memory_after = if ($script:HubAlive) { Get-ProcessMetrics $script:HubProcessId } else { $null }
  }
  $script:PhaseRecords.Add($phase)
  return $phase
}

function Invoke-CliPreview {
  param([string]$Name, [string]$TargetLabel, [string[]]$Paths, [string]$Pattern, [string]$Layout, [long]$GenerateMs = 0, [int]$TimeoutSec = 1200)
  Initialize-RhBenchFs
  $safe = $Name.Replace(":", "_").Replace("/", "_")
  $pathsFile = Join-Path $script:RunRoot ("cli-paths-" + $safe + ".txt")
  $writeSw = [System.Diagnostics.Stopwatch]::StartNew()
  [RhBenchFs]::WriteLines($pathsFile, $Paths) | Out-Null
  $writeSw.Stop()
  $rulesFile = Join-Path $script:RunRoot ("cli-rules-" + $safe + ".json")
  [System.IO.File]::WriteAllText($rulesFile, (New-RuleSetJson $Pattern), (New-Object System.Text.UTF8Encoding($false)))
  $dataDir = Join-Path $script:RunRoot ("cli-data-" + $safe)
  $stdoutFile = Join-Path $script:RunRoot ("cli-" + $safe + ".stdout.json")
  $stderrFile = Join-Path $script:RunRoot ("cli-" + $safe + ".stderr.log")
  $argList = @("--cli", "preview", "--paths-file", $pathsFile, "--rules-file", $rulesFile, "--summary", "--data-dir", $dataDir)
  $quoted = @()
  foreach ($a in $argList) {
    if ($a -match '[\s"]') { $quoted += ('"' + ($a -replace '"', '\"') + '"') } else { $quoted += $a }
  }
  $startMs = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  $proc = Start-Process -FilePath $script:HubExe -ArgumentList ($quoted -join " ") -PassThru -WindowStyle Hidden `
    -RedirectStandardOutput $stdoutFile -RedirectStandardError $stderrFile
  $peakWs = [long]0
  $timedOut = $false
  while (-not $proc.HasExited) {
    try { $proc.Refresh(); if ($proc.WorkingSet64 -gt $peakWs) { $peakWs = [long]$proc.WorkingSet64 } } catch {}
    if ($sw.Elapsed.TotalSeconds -gt $TimeoutSec) {
      $timedOut = $true
      try { $proc.Kill() } catch {}
      break
    }
    Start-Sleep -Milliseconds 100
  }
  try { $proc.WaitForExit(5000) | Out-Null } catch {}
  $sw.Stop()
  $endMs = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
  $exitCode = $null
  $peakOs = [long]0
  try { $exitCode = $proc.ExitCode } catch {}
  try { $peakOs = [long]$proc.PeakWorkingSet64 } catch {}
  if ($peakOs -gt $peakWs) { $peakWs = $peakOs }
  $stdoutBytes = if (Test-Path -LiteralPath $stdoutFile) { (Get-Item -LiteralPath $stdoutFile).Length } else { 0 }
  $stdoutText = if (Test-Path -LiteralPath $stdoutFile) { [System.IO.File]::ReadAllText($stdoutFile) } else { "" }
  $summary = $null
  if ($stdoutText) {
    $summary = [ordered]@{
      ready = (Get-SummaryIntField -Text $stdoutText -Name "ready")
      conflict = (Get-SummaryIntField -Text $stdoutText -Name "conflict")
      error = (Get-SummaryIntField -Text $stdoutText -Name "error")
      unchanged = (Get-SummaryIntField -Text $stdoutText -Name "unchanged")
      skipped = (Get-SummaryIntField -Text $stdoutText -Name "skipped")
    }
  }
  $ok = (-not $timedOut) -and ($exitCode -eq 0) -and ($stdoutText -match '"ok"\s*:\s*true')
  $phase = [ordered]@{
    name = ("scale.cli_preview:" + $Name)
    kind = "cli_preview_summary"
    target = $TargetLabel
    layout = $Layout
    item_count = $Paths.Count
    rule = 'strip_prefix: ' + $Pattern
    generate_ms = $GenerateMs
    paths_file_write_ms = [long]$writeSw.ElapsedMilliseconds
    paths_file_bytes = if (Test-Path -LiteralPath $pathsFile) { (Get-Item -LiteralPath $pathsFile).Length } else { 0 }
    wall_ms = [long]$sw.ElapsedMilliseconds
    exit_code = $exitCode
    timed_out = $timedOut
    stdout_bytes = $stdoutBytes
    items_omitted = if ($stdoutText -match '"items_omitted"\s*:\s*true') { $true } else { $false }
    summary = $summary
    peak_working_set_bytes = $peakWs
    ok = $ok
    error = if ($ok) { $null } else { "exit=" + [string]$exitCode + ", timed_out=" + [string]$timedOut }
    started_utc_ms = $startMs
    ended_utc_ms = $endMs
  }
  $script:PhaseRecords.Add($phase)
  return $phase
}

function Invoke-CancelCase {
  param([int]$Count, [string]$DatasetDir, [string]$Layout, [long]$GenerateMs, [string]$Pattern)
  Initialize-RhBenchFs
  $paths = Get-ScalePaths -Root $DatasetDir -Layout $Layout
  $buildSw = [System.Diagnostics.Stopwatch]::StartNew()
  $body = New-PlanBody -Paths $paths -Pattern $Pattern -Async
  $bodyFile = Join-Path $script:RunRoot ("cancel-" + $Count + ".body.json")
  [System.IO.File]::WriteAllText($bodyFile, $body, (New-Object System.Text.UTF8Encoding($false)))
  $buildSw.Stop()
  $emptyBodyFile = Join-Path $script:RunRoot "empty-body.json"
  [System.IO.File]::WriteAllText($emptyBodyFile, "{}", (New-Object System.Text.UTF8Encoding($false)))
  $submit = Invoke-HubRawRequest -Method "POST" -PathAndQuery "/api/v1/jobs?summary=1" -BodyFile $bodyFile -TimeoutSec $SyntheticPhaseTimeoutSec
  $jobId = $null
  if ($submit.ok) {
    $idMatch = [regex]::Match($submit.text, '"id"\s*:\s*"([0-9a-f]+)"')
    if ($idMatch.Success) { $jobId = $idMatch.Groups[1].Value }
  }
  if (-not $jobId) {
    $phase = [ordered]@{
      name = ("cancel:" + $Count); kind = "cancel"; item_count = $Count; layout = $Layout
      generate_ms = $GenerateMs; ok = $false; passed = $false
      error = ("async submit failed: " + [string]$submit.error + " http=" + [string]$submit.http_status)
    }
    $script:PhaseRecords.Add($phase)
    return $phase
  }
  Start-Sleep -Milliseconds $CancelDelayMs
  $cancelStart = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
  $cancel = Invoke-HubRawRequest -Method "POST" -PathAndQuery ("/api/v1/jobs/" + $jobId + "/cancel") -BodyFile $emptyBodyFile -TimeoutSec $CancelTimeoutSec
  $cancelEnd = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
  $cancelState = $null
  if ($cancel.ok) {
    $stateMatch = [regex]::Match($cancel.text, '"state"\s*:\s*"([a-z_]+)"')
    if ($stateMatch.Success) { $cancelState = $stateMatch.Groups[1].Value }
  }
  $terminalStates = @("succeeded", "partial", "failed", "cancelled", "undone", "undo_partial")
  $finalText = $cancel.text
  $finalState = $cancelState
  $pollDeadline = [DateTime]::UtcNow.AddSeconds($CancelTimeoutSec)
  while ($cancel.ok -and ($finalState -notin $terminalStates) -and ([DateTime]::UtcNow -lt $pollDeadline)) {
    Start-Sleep -Milliseconds 200
    $poll = Invoke-HubRawRequest -Method "GET" -PathAndQuery ("/api/v1/jobs/" + $jobId + "?summary=1") -TimeoutSec 60
    if ($poll.ok) {
      $finalText = $poll.text
      $pollMatch = [regex]::Match($poll.text, '"state"\s*:\s*"([a-z_]+)"')
      if ($pollMatch.Success) { $finalState = $pollMatch.Groups[1].Value }
    }
  }
  $summary = [ordered]@{
    done = (Get-SummaryIntField -Text $finalText -Name "done")
    failed = (Get-SummaryIntField -Text $finalText -Name "failed")
    cancelled = (Get-SummaryIntField -Text $finalText -Name "cancelled")
    pending = (Get-SummaryIntField -Text $finalText -Name "pending")
    unchanged = (Get-SummaryIntField -Text $finalText -Name "unchanged")
    skipped = (Get-SummaryIntField -Text $finalText -Name "skipped")
  }
  $cancelWithin2s = ($cancel.ok -and ($cancel.wall_ms -le 2000))
  $cancelUnder1mb = ($cancel.ok -and ($cancel.response_bytes -lt (1024 * 1024)))
  $cancelItemsOmitted = if ($cancel.text -match '"items_omitted"\s*:\s*true') { $true } else { $false }
  $finalCancelled = ($finalState -eq "cancelled")
  $passed = ($cancelWithin2s -and $cancelUnder1mb -and $finalCancelled)
  $fullCompare = $null
  if ($CancelFullCompare) {
    $fullStart = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
    $full = Invoke-HubRawRequest -Method "GET" -PathAndQuery ("/api/v1/jobs/" + $jobId + "?summary=0") -TimeoutSec $CancelTimeoutSec
    $fullEnd = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
    $fullCompare = [ordered]@{
      wall_ms = $full.wall_ms
      response_bytes = $full.response_bytes
      http_status = $full.http_status
      ok = $full.ok
      error = $full.error
      elapsed_ms = ($fullEnd - $fullStart)
      note = "GET /jobs/{id}?summary=0 returns the legacy full job payload (all items); it is the size/time the cancel response used to carry."
    }
  }
  $phase = [ordered]@{
    name = ("cancel:" + $Count)
    kind = "cancel"
    target = ("synthetic:cancel-" + $Count)
    layout = $Layout
    item_count = $Count
    rule = 'strip_prefix: ' + $Pattern
    job_id = $jobId
    generate_ms = $GenerateMs
    request_build_ms = [long]$buildSw.ElapsedMilliseconds
    request_bytes = (Get-Item -LiteralPath $bodyFile).Length
    submit_wall_ms = $submit.wall_ms
    submit_response_bytes = $submit.response_bytes
    submit_items_omitted = if ($submit.text -match '"items_omitted"\s*:\s*true') { $true } else { $false }
    cancel_delay_ms = $CancelDelayMs
    cancel_wall_ms = $cancel.wall_ms
    cancel_response_bytes = $cancel.response_bytes
    cancel_http_status = $cancel.http_status
    cancel_state = $cancelState
    cancel_items_omitted = $cancelItemsOmitted
    cancel_item_count = (Get-JsonIntField -Text $cancel.text -Name "item_count")
    final_state = $finalState
    summary = $summary
    cancel_within_2s = $cancelWithin2s
    cancel_response_under_1mb = $cancelUnder1mb
    final_cancelled = $finalCancelled
    passed = $passed
    full_response_compare = $fullCompare
    started_utc_ms = $cancelStart
    ended_utc_ms = $cancelEnd
    error = $cancel.error
    hub_memory_after = if ($script:HubAlive) { Get-ProcessMetrics $script:HubProcessId } else { $null }
  }
  $script:PhaseRecords.Add($phase)
  return $phase
}

function New-SyntheticFiles {
  param([string]$Directory, [int]$Count)
  $sw = [System.Diagnostics.Stopwatch]::StartNew()
  [System.IO.Directory]::CreateDirectory($Directory) | Out-Null
  for ($i = 1; $i -le $Count; $i++) {
    $name = ("{0:D5}-item-{0:D5}.txt" -f $i)
    [System.IO.File]::WriteAllText([System.IO.Path]::Combine($Directory, $name), "bench")
  }
  $sw.Stop()
  return [long]$sw.ElapsedMilliseconds
}

function Get-DatasetCounts {
  param([string]$Directory, [int]$Count)
  $old = 0; $new = 0; $other = 0; $errors = 0
  try {
    foreach ($p in [System.IO.Directory]::GetFiles($Directory)) {
      $n = [System.IO.Path]::GetFileName($p)
      if ($n -match '^[0-9]{5}-item-[0-9]{5}\.txt$') { $old++ }
      elseif ($n -match '^item-[0-9]{5}\.txt$') { $new++ }
      else { $other++ }
    }
  } catch { $errors++ }
  return [ordered]@{
    expected = $Count
    old_pattern = $old
    new_pattern = $new
    other = $other
    errors = $errors
  }
}

function Invoke-SyntheticApply {
  param([string]$Name, [string]$Dataset, [string]$Directory, [int]$Count, [string]$Mode, [string]$OutputDir, [string]$Pattern, [int]$TimeoutSec)
  $paths = @([System.IO.Directory]::GetFiles($Directory) | Sort-Object)
  foreach ($p in $paths) { Assert-SyntheticPath $p }
  if ($Mode -ne "inplace") {
    if (-not (Test-Path -LiteralPath $OutputDir -PathType Container)) {
      [System.IO.Directory]::CreateDirectory($OutputDir) | Out-Null
    }
    Assert-SyntheticPath $OutputDir
  }
  $buildSw = [System.Diagnostics.Stopwatch]::StartNew()
  $body = New-PlanBody -Paths $paths -Pattern $Pattern -OutputMode $Mode -OutputDir $OutputDir
  $bytes = [System.Text.Encoding]::UTF8.GetBytes($body)
  $buildSw.Stop()
  $startMs = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
  $res = Invoke-HubRequest -Method "POST" -PathAndQuery "/api/v1/jobs" -Body $bytes -TimeoutSec $TimeoutSec
  $endMs = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
  $phase = [ordered]@{
    name = $Name
    kind = "apply"
    dataset = $Dataset
    mode = $Mode
    item_count = $Count
    rule = 'strip_prefix: ' + $Pattern
    request_build_ms = [long]$buildSw.ElapsedMilliseconds
    request_bytes = $bytes.Length
    started_utc_ms = $startMs
    ended_utc_ms = $endMs
    elapsed_ms = ($EndMs - $startMs)
    http_ms = $res.http_ms
    parse_ms = $res.parse_ms
    total_ms = $res.total_ms
    response_bytes = $res.response_bytes
    ok = $res.ok
    http_status = $res.http_status
    error = $res.error
    timed_out = [bool]$res.timed_out
    job_id = $null
    state = $null
    summary = $null
    hub_memory_after = if ($script:HubAlive) { Get-ProcessMetrics $script:HubProcessId } else { $null }
  }
  if ($res.json -and $res.json.data) {
    $d = $res.json.data
    if ($d.PSObject.Properties.Name -contains "id") { $phase["job_id"] = $d.id }
    if ($d.PSObject.Properties.Name -contains "state") { $phase["state"] = $d.state }
    if ($d.PSObject.Properties.Name -contains "summary") {
      $s = $d.summary
      $phase["summary"] = [ordered]@{
        done = $s.done
        failed = $s.failed
        unchanged = $s.unchanged
        skipped = $s.skipped
        pending = $s.pending
      }
    }
  }
  $script:PhaseRecords.Add($phase)
  return [pscustomobject]@{ phase = $phase; json = $res.json; ok = $res.ok; error = $res.error }
}

function Invoke-SyntheticUndo {
  param([string]$Name, [string]$Dataset, [string]$JobId, [int]$Count, [int]$TimeoutSec)
  $startMs = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
  $res = Invoke-HubRequest -Method "POST" -PathAndQuery ("/api/v1/jobs/" + $JobId + "/undo") -Body ([System.Text.Encoding]::UTF8.GetBytes("{}")) -TimeoutSec $TimeoutSec
  $endMs = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
  $phase = [ordered]@{
    name = $Name
    kind = "undo"
    dataset = $Dataset
    item_count = $Count
    job_id = $JobId
    started_utc_ms = $startMs
    ended_utc_ms = $endMs
    elapsed_ms = ($EndMs - $startMs)
    http_ms = $res.http_ms
    parse_ms = $res.parse_ms
    total_ms = $res.total_ms
    response_bytes = $res.response_bytes
    ok = $res.ok
    http_status = $res.http_status
    error = $res.error
    timed_out = [bool]$res.timed_out
    state = $null
    summary = $null
    hub_memory_after = if ($script:HubAlive) { Get-ProcessMetrics $script:HubProcessId } else { $null }
  }
  if ($res.json -and $res.json.data) {
    $d = $res.json.data
    if ($d.PSObject.Properties.Name -contains "state") { $phase["state"] = $d.state }
    if ($d.PSObject.Properties.Name -contains "summary") {
      $s = $d.summary
      $phase["summary"] = [ordered]@{
        undone = $s.undone
        undo_failed = $s.undo_failed
        done = $s.done
        failed = $s.failed
      }
    }
  }
  $script:PhaseRecords.Add($phase)
  return [pscustomobject]@{ phase = $phase; json = $res.json; ok = $res.ok; error = $res.error }
}

function Stop-DedicatedHub {
  if ($script:HubProcess) {
    try {
      if (-not $script:HubProcess.HasExited) {
        Stop-Process -Id $script:HubProcess.Id -Force -ErrorAction SilentlyContinue
        try { $script:HubProcess.WaitForExit(5000) | Out-Null } catch {}
      }
    } catch {}
    $script:HubProcess = $null
  }
  $script:HubAlive = $false
}

function Write-Usage {
  Write-Host "RenameHub large-directory benchmark"
  Write-Host ""
  Write-Host "Usage:"
  Write-Host "  `$env:RENAME_BENCH_ROOT = '<absolute path to read-only benchmark root>'"
  Write-Host "  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\bench-large-dir.ps1"
  Write-Host ""
  Write-Host "The bench root is read-only. Rename/copy/undo tests run only in a synthetic temp directory."
  Write-Host "Set RENAME_BENCH_ROOT or pass -BenchRoot; the script has no default drive letter."
}

# ---------------------------------------------------------------------------
# 0. Resolve parameters and safety guards
# ---------------------------------------------------------------------------

if ($Quick) {
  if (-not $PSBoundParameters.ContainsKey("ShallowDepth")) { $ShallowDepth = 2 }
  if (-not $PSBoundParameters.ContainsKey("SampleCap")) { $SampleCap = 2000 }
  if (-not $PSBoundParameters.ContainsKey("SampleTimeBudgetSec")) { $SampleTimeBudgetSec = 30 }
  if (-not $PSBoundParameters.ContainsKey("ProbeCap")) { $ProbeCap = 5000 }
  if (-not $PSBoundParameters.ContainsKey("ProbeTimeBudgetSec")) { $ProbeTimeBudgetSec = 30 }
  if (-not $PSBoundParameters.ContainsKey("HubScanLimit")) { $HubScanLimit = 1000 }
  if (-not $PSBoundParameters.ContainsKey("PreviewSampleMax")) { $PreviewSampleMax = 500 }
  if (-not $PSBoundParameters.ContainsKey("SyntheticCounts")) { $SyntheticCounts = "100,1000" }
}

if ([string]::IsNullOrWhiteSpace($BenchRoot)) {
  Write-Usage
  exit 2
}

try {
  $script:BenchRoot = [System.IO.Path]::GetFullPath($BenchRoot)
} catch {
  Write-Host ("invalid bench root: " + $_.Exception.Message)
  exit 2
}
if ($script:BenchRoot.Length -gt 3) { $script:BenchRoot = $script:BenchRoot.TrimEnd('\') }
$script:BenchPrefix = if ($script:BenchRoot.EndsWith('\')) { $script:BenchRoot } else { $script:BenchRoot + '\' }

if (-not (Test-Path -LiteralPath $script:BenchRoot -PathType Container)) {
  Write-Host ("bench root does not exist or is not a directory: " + $script:BenchRoot)
  exit 2
}

if (-not $OutDir) {
  $OutDir = Join-Path $script:RepoRoot ("artifacts\bench\" + $script:Stamp)
}
$script:OutDir = [System.IO.Path]::GetFullPath($OutDir)
New-Item -ItemType Directory -Force -Path $script:OutDir | Out-Null

if (-not $HubExe) { $HubExe = Join-Path $script:RepoRoot "build\bin\Release\rh-hub.exe" }
$script:HubExe = $HubExe
if (-not $WebRoot) { $WebRoot = Join-Path $script:RepoRoot "engine\web" }
$script:WebRoot = $WebRoot

$runTag = $script:Stamp + "-" + [guid]::NewGuid().ToString("N").Substring(0, 8)
if ($SyntheticRoot) {
  $script:RunRoot = [System.IO.Path]::GetFullPath($SyntheticRoot)
} else {
  $script:RunRoot = Join-Path $env:TEMP ("renamehub-bench-" + $runTag)
}
$script:SynthRoot = Join-Path $script:RunRoot "synthetic"
if ((Test-PathUnderRoot $script:RunRoot $script:BenchRoot) -or
    (Test-PathUnderRoot $script:BenchRoot $script:RunRoot)) {
  Write-Host "refusing to use a synthetic root that overlaps the read-only bench root:"
  Write-Host ("  bench root: " + $script:BenchRoot)
  Write-Host ("  synthetic root: " + $script:RunRoot)
  exit 2
}
if ($script:RunRoot -eq $script:BenchRoot) {
  Write-Host "refusing to use the bench root as synthetic root"
  exit 2
}

Write-Step "RenameHub large-directory benchmark"
Write-Host ("Bench root (read-only): " + $script:BenchRoot)
Write-Host ("Output directory      : " + $script:OutDir)
Write-Host ("Temp/synthetic root   : " + $script:RunRoot)
Write-Host ("Hub executable        : " + $script:HubExe)

# ---------------------------------------------------------------------------
# 1. Environment snapshot
# ---------------------------------------------------------------------------

Write-Step "Collecting environment information"

function Get-CimSafe {
  param([string]$Class)
  try { return @(Get-CimInstance -ClassName $Class -ErrorAction Stop) } catch { return @() }
}

$osList = @(Get-CimSafe "Win32_OperatingSystem")
$csList = @(Get-CimSafe "Win32_ComputerSystem")
$cpuList = @(Get-CimSafe "Win32_Processor")
$os = if ($osList.Count -gt 0) { $osList[0] } else { $null }
$cs = if ($csList.Count -gt 0) { $csList[0] } else { $null }
$cpu = if ($cpuList.Count -gt 0) { $cpuList[0] } else { $null }

$benchVolume = $null
$benchDisk = $null
try {
  $rootPath = [System.IO.Path]::GetPathRoot($script:BenchRoot)
  if ($rootPath -match '^([A-Za-z]):\\$') {
    $dl = $Matches[1]
    $vol = Get-Volume -DriveLetter $dl -ErrorAction Stop
    $benchVolume = [ordered]@{
      drive_letter = $dl
      file_system = $vol.FileSystem
      file_system_label = $vol.FileSystemLabel
      size_bytes = [long]$vol.Size
      size_remaining_bytes = [long]$vol.SizeRemaining
      health_status = [string]$vol.HealthStatus
    }
    try {
      $pd = Get-Partition -DriveLetter $dl -ErrorAction Stop | Get-Disk -ErrorAction Stop | Get-PhysicalDisk -ErrorAction Stop
      $benchDisk = [ordered]@{
        friendly_name = $pd.FriendlyName
        media_type = [string]$pd.MediaType
        bus_type = [string]$pd.BusType
        size_bytes = [long]$pd.Size
        health_status = [string]$pd.HealthStatus
      }
    } catch {
      $benchDisk = [ordered]@{ error = $_.Exception.Message }
    }
  }
} catch {
  $benchVolume = [ordered]@{ error = $_.Exception.Message }
}

$gitHead = $null; $gitSubject = $null; $gitDirty = @()
try {
  $gitHead = (& git -C $script:RepoRoot rev-parse HEAD 2>$null | Select-Object -First 1)
  $gitSubject = (& git -C $script:RepoRoot log -1 --format="%h %ad %s" --date=iso-strict 2>$null | Select-Object -First 1)
  $gitDirty = @(& git -C $script:RepoRoot status --porcelain 2>$null)
} catch {}

$versionFile = $null
try { $versionFile = (Get-Content -LiteralPath (Join-Path $script:RepoRoot "VERSION") -Raw -ErrorAction Stop).Trim() } catch {}

$hubExeInfo = [ordered]@{
  path = $script:HubExe
  exists = (Test-Path -LiteralPath $script:HubExe -PathType Leaf)
  sha256 = $null
  file_version = $null
  last_write_local = $null
}
if ($hubExeInfo.exists) {
  $hubExeInfo.sha256 = Get-FileSha256 $script:HubExe
  try { $hubExeInfo.file_version = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($script:HubExe).FileVersion } catch {}
  try { $hubExeInfo.last_write_local = (Get-Item -LiteralPath $script:HubExe).LastWriteTime.ToString("yyyy-MM-ddTHH:mm:sszzz") } catch {}
}

$existingHub = $null
try {
  $h = Invoke-RestMethod -Uri "http://127.0.0.1:18420/api/v1/health" -TimeoutSec 2
  if ($h -and $h.ok) {
    $existingHub = [ordered]@{
      url = "http://127.0.0.1:18420"
      status = $h.data.status
      version = $h.data.version
      git_commit = $h.data.git_commit
      uptime_s = $h.data.uptime_s
    }
  }
} catch {}

$envInfo = [ordered]@{
  generated_at_local = (Get-Date).ToString("yyyy-MM-ddTHH:mm:sszzz")
  generated_at_utc = [DateTime]::UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ")
  hostname = $env:COMPUTERNAME
  user = $env:USERNAME
  powershell_version = $PSVersionTable.PSVersion.ToString()
  os_caption = if ($os) { $os.Caption } else { $null }
  os_version = if ($os) { $os.Version } else { $null }
  os_build = if ($os) { $os.BuildNumber } else { $null }
  os_architecture = if ($os) { $os.OSArchitecture } else { $null }
  cpu_name = if ($cpu) { $cpu.Name } else { $null }
  cpu_cores = if ($cpu) { $cpu.NumberOfCores } else { $null }
  cpu_logical_processors = if ($cpu) { $cpu.NumberOfLogicalProcessors } else { $null }
  total_physical_memory_bytes = if ($cs) { [long]$cs.TotalPhysicalMemory } else { $null }
  free_physical_memory_bytes = if ($os) { [long]$os.FreePhysicalMemory * 1024 } else { $null }
  bench_root = $script:BenchRoot
  bench_volume = $benchVolume
  bench_physical_disk = $benchDisk
  repo_root = $script:RepoRoot
  version_file = $versionFile
  git_head = $gitHead
  git_head_subject = $gitSubject
  git_dirty_count = @($gitDirty).Count
  git_dirty_files = @($gitDirty)
  hub_exe = $hubExeInfo
  existing_local_hub = $existingHub
  temp_dir = $env:TEMP
}

Write-Host ("OS: " + $envInfo.os_caption + " (" + $envInfo.os_version + ", build " + $envInfo.os_build + ")")
Write-Host ("CPU: " + $envInfo.cpu_name + " / " + $envInfo.cpu_logical_processors + " logical")
Write-Host ("Memory: " + (Fmt-Bytes ([double]$envInfo.total_physical_memory_bytes)))
if ($benchVolume -and $benchVolume.Contains("file_system")) {
  Write-Host ("Bench volume: " + $benchVolume.drive_letter + ": " + $benchVolume.file_system + ", " +
              (Fmt-Bytes $benchVolume.size_bytes) + " total, " + (Fmt-Bytes $benchVolume.size_remaining_bytes) + " free")
}
if ($benchDisk -and $benchDisk.Contains("media_type")) {
  Write-Host ("Bench disk: " + $benchDisk.friendly_name + " / " + $benchDisk.media_type + " / " + $benchDisk.bus_type)
}
Write-Host ("Git HEAD: " + $gitHead + " (dirty files: " + @($gitDirty).Count + ")")

$errors = $script:Errors
$warnings = $script:Warnings

# ---------------------------------------------------------------------------
# 2. Native read-only benchmark on the bench root
# ---------------------------------------------------------------------------

$readOnlyPerformed = $false
$rootListing = $null
$shallow = $null
$fullProbe = $null
$sampleRecords = @()
$sampleSelection = [pscustomobject]@{ method = "skipped"; elapsed_ms = 0; samples = @() }
$collectedPaths = New-Object System.Collections.Generic.List[string]
$explicitSamples = @()

if (-not $SkipReadOnly) {
$readOnlyPerformed = $true
Write-Step "Native read-only benchmark"

$rootListing = Measure-DirectListing -Path $script:BenchRoot
Write-Host ("Root direct listing: entries=" + $rootListing.entries + " dirs=" + $rootListing.directories +
            " files=" + $rootListing.files + " elapsed=" + $rootListing.elapsed_ms + " ms")

$shallow = Measure-ShallowTree -Root $script:BenchRoot -MaxDepth $ShallowDepth -Cap $ShallowCap -TimeBudgetSec $ShallowTimeBudgetSec
Write-Host ("Shallow tree (depth <= " + $ShallowDepth + "): entries=" + $shallow.entries +
            " files=" + $shallow.files + " dirs=" + $shallow.directories + " bytes=" + (Fmt-Bytes $shallow.bytes) +
            " errors=" + $shallow.errors + " capped=" + $shallow.capped + " (" + $shallow.cap_reason + ")" +
            " elapsed=" + $shallow.elapsed_ms + " ms")

$explicitSamples = @()
if ($SampleDirs) {
  $explicitSamples = @($SampleDirs -split ';' | ForEach-Object { $_.Trim() } | Where-Object { $_ })
}
$sampleSelection = Select-BenchSamples -Root $script:BenchRoot -Explicit $explicitSamples
Write-Host ("Sample selection (" + $sampleSelection.method + "): " + @($sampleSelection.samples).Count + " samples in " +
            $sampleSelection.elapsed_ms + " ms")

$fullProbe = $null
if (-not $SkipFullProbe) {
  Write-Host ("Bounded full-tree probe: cap=" + $ProbeCap + " entries, budget=" + $ProbeTimeBudgetSec + " s ...")
  $fullProbeResult = Measure-RecursiveTree -Root $script:BenchRoot -Cap $ProbeCap -TimeBudgetSec $ProbeTimeBudgetSec
  $fullProbe = $fullProbeResult.summary
  Write-Host ("Bounded full-tree probe: entries=" + $fullProbe.entries + " files=" + $fullProbe.files +
              " dirs=" + $fullProbe.directories + " bytes=" + (Fmt-Bytes $fullProbe.bytes) +
              " errors=" + $fullProbe.errors + " capped=" + $fullProbe.capped + " (" + $fullProbe.cap_reason + ")" +
              " elapsed=" + $fullProbe.elapsed_ms + " ms")
}

$collectedPaths = New-Object System.Collections.Generic.List[string]
$sampleRecords = @()
$sampleIndex = 0
foreach ($sample in $sampleSelection.samples) {
  $sampleIndex++
  $label = ("sample-{0:D2}" -f $sampleIndex)
  Write-Host ($label + " (" + $sample.relative_path + "): recursive scan, cap=" + $SampleCap +
              " entries, budget=" + $SampleTimeBudgetSec + " s ...")
  $collect = 0
  if (-not $SkipHub -and $collectedPaths.Count -lt $PreviewSampleMax) {
    $collect = $PreviewSampleMax - $collectedPaths.Count
  }
  $scan = Measure-RecursiveTree -Root $sample.full -Cap $SampleCap -TimeBudgetSec $SampleTimeBudgetSec -CollectPathsLimit $collect
  $summary = $scan.summary
  $summary["label"] = $label
  $summary["relative_path"] = $sample.relative_path
  $summary["selected_by"] = $sample.selected_by
  $summary.Remove("path")
  if ($collect -gt 0 -and $scan.paths) {
    foreach ($p in $scan.paths) {
      if ($collectedPaths.Count -lt $PreviewSampleMax) { $collectedPaths.Add($p) }
    }
  }
  $sampleRecords += $summary
  Write-Host ($label + ": entries=" + $summary.entries + " files=" + $summary.files +
              " dirs=" + $summary.directories + " bytes=" + (Fmt-Bytes $summary.bytes) +
              " errors=" + $summary.errors + " capped=" + $summary.capped +
              " elapsed=" + $summary.elapsed_ms + " ms")
}

Write-Host ("Collected sampled file paths for read-only preview: " + $collectedPaths.Count)
}

# ---------------------------------------------------------------------------
# 3. Start dedicated local Hub and run read-only Hub phases
# ---------------------------------------------------------------------------

$hubInfo = [ordered]@{
  started = $false
  dedicated = $true
  base_url = $null
  port = $null
  pid = $null
  data_dir = $null
  health = $null
  error = $null
  stdout_log_bytes = $null
  stderr_log_bytes = $null
  memory = $null
}

$hubPhases = [ordered]@{
  root_list = $null
  root_scan_prefix = $null
  sample_scans = @()
  preview_planning = @()
  notes = @()
}

$canUseHub = (-not $SkipHub) -and (Test-Path -LiteralPath $script:HubExe -PathType Leaf)
if ((-not $SkipHub) -and (-not $canUseHub)) {
  $msg = "hub executable not found: " + $script:HubExe
  $errors.Add($msg)
  $hubInfo["error"] = $msg
}

if ($canUseHub) {
  Write-Step "Starting dedicated local Hub"
  try {
    $listener = New-Object System.Net.Sockets.TcpListener([System.Net.IPAddress]::Loopback, 0)
    $listener.Start()
    $port = [int]$listener.LocalEndpoint.Port
    $listener.Stop()
  } catch {
    $port = 18421
  }
  $script:HubDataDir = Join-Path $script:RunRoot "hub-data"
  [System.IO.Directory]::CreateDirectory($script:HubDataDir) | Out-Null
  $script:HubStdOut = Join-Path $script:RunRoot "hub.stdout.log"
  $script:HubStdErr = Join-Path $script:RunRoot "hub.stderr.log"
  $script:HubBase = "http://127.0.0.1:" + $port
  $argList = @(
    "--host", "127.0.0.1",
    "--port", [string]$port,
    "--web-root", $script:WebRoot,
    "--data-dir", $script:HubDataDir
  )
  $quotedArgs = @()
  foreach ($a in $argList) {
    if ($a -match '[\s"]') { $quotedArgs += ('"' + ($a -replace '"', '\"') + '"') } else { $quotedArgs += $a }
  }
  try {
    $script:HubProcess = Start-Process -FilePath $script:HubExe -ArgumentList ($quotedArgs -join " ") -PassThru -WindowStyle Hidden `
      -RedirectStandardOutput $script:HubStdOut -RedirectStandardError $script:HubStdErr
    $script:HubProcessId = [int]$script:HubProcess.Id
    $ready = $false
    for ($attempt = 0; $attempt -lt 80; $attempt++) {
      try {
        $h = Invoke-RestMethod -Uri ($script:HubBase + "/api/v1/health") -TimeoutSec 2
        if ($h.ok) { $ready = $true; break }
      } catch {}
      Start-Sleep -Milliseconds 250
    }
    if (-not $ready) { throw "hub did not become ready within 20 s" }
    $script:HubAlive = $true
    $page = Invoke-WebRequest -Uri ($script:HubBase + "/") -UseBasicParsing -TimeoutSec 15
    $tokenMatch = [regex]::Match($page.Content, 'name="rh-token" content="([0-9a-f]+)"')
    if (-not $tokenMatch.Success) { throw "session token meta tag was not found in the served page" }
    $script:HubToken = $tokenMatch.Groups[1].Value
    $script:HubHeaders = @{ "X-RH-Token" = $script:HubToken }
    $health = Invoke-RestMethod -Uri ($script:HubBase + "/api/v1/health") -TimeoutSec 5
    $hubInfo["started"] = $true
    $hubInfo["base_url"] = $script:HubBase
    $hubInfo["port"] = $port
    $hubInfo["pid"] = $script:HubProcessId
    $hubInfo["data_dir"] = $script:HubDataDir
    $hubInfo["health"] = [ordered]@{
      status = $health.data.status
      version = $health.data.version
      git_commit = $health.data.git_commit
      db = $health.data.db
      uptime_s = $health.data.uptime_s
    }
    Write-Host ("Hub ready on " + $script:HubBase + " (pid " + $script:HubProcessId + ", version " + $health.data.version +
                ", commit " + $health.data.git_commit + ")")
    $script:WsFile = Join-Path $script:RunRoot "hub-ws.csv"
    $script:WsStopFile = Join-Path $script:RunRoot "hub-ws.stop"
    $script:WsPoller = Start-WsPoller -TargetPid $script:HubProcessId -OutFile $script:WsFile -StopFile $script:WsStopFile
  } catch {
    $msg = "dedicated hub failed to start: " + $_.Exception.Message
    $errors.Add($msg)
    $hubInfo["error"] = $msg
    Write-Host $msg
    Stop-DedicatedHub
  }
}

if ($script:HubAlive -and $readOnlyPerformed) {
  Write-Step "Hub read-only benchmark (fs/list, fs/scan, preview)"

  $rootListQuery = "/api/v1/fs/list?path=" + [uri]::EscapeDataString($script:BenchRoot) + "&limit=200"
  $rootList = Invoke-HubGetPhase -Name "hub.root_list" -Kind "fs_list" -QueryPath $rootListQuery -TargetPath $script:BenchRoot -TimeoutSec 120
  $hubPhases["root_list"] = $rootList.phase
  if ($rootList.ok) {
    Write-Host ("Hub root list: entries=" + $rootList.phase.entry_count + " dirs=" + $rootList.phase.directories +
                " has_more=" + $rootList.phase.has_more + " elapsed=" + $rootList.phase.elapsed_ms + " ms")
  } else {
    $errors.Add("hub.root_list failed: " + $rootList.error)
    Write-Host ("Hub root list failed: " + $rootList.error)
  }

  $rootScanQuery = "/api/v1/fs/scan?path=" + [uri]::EscapeDataString($script:BenchRoot) +
                   "&recursive=1&include_files=1&include_dirs=1&limit=" + $HubScanLimit
  $rootScan = Invoke-HubGetPhase -Name "hub.root_scan_prefix" -Kind "fs_scan" -QueryPath $rootScanQuery -TargetPath $script:BenchRoot -TimeoutSec 300
  $hubPhases["root_scan_prefix"] = $rootScan.phase
  if ($rootScan.ok) {
    Write-Host ("Hub root scan prefix (limit " + $HubScanLimit + "): entries=" + $rootScan.phase.entry_count +
                " files=" + $rootScan.phase.files + " dirs=" + $rootScan.phase.directories +
                " has_more=" + $rootScan.phase.has_more + " elapsed=" + $rootScan.phase.elapsed_ms + " ms")
  } else {
    $errors.Add("hub.root_scan_prefix failed: " + $rootScan.error)
    Write-Host ("Hub root scan prefix failed: " + $rootScan.error)
  }

  $sampleScans = @()
  foreach ($sample in $sampleSelection.samples) {
    $rel = $sample.relative_path
    $query = "/api/v1/fs/scan?path=" + [uri]::EscapeDataString($sample.full) +
             "&recursive=1&include_files=1&include_dirs=1&limit=" + $HubScanLimit
    $res = Invoke-HubGetPhase -Name ("hub.scan:" + $rel) -Kind "fs_scan" -QueryPath $query -TargetPath $rel -TimeoutSec 300
    $sampleScans += $res.phase
    if ($res.ok) {
      Write-Host ("Hub scan " + $rel + ": entries=" + $res.phase.entry_count + " files=" + $res.phase.files +
                  " dirs=" + $res.phase.directories + " has_more=" + $res.phase.has_more +
                  " elapsed=" + $res.phase.elapsed_ms + " ms")
    } else {
      $errors.Add("hub scan failed for " + $rel + ": " + $res.error)
      Write-Host ("Hub scan failed for " + $rel + ": " + $res.error)
    }
  }
  $hubPhases["sample_scans"] = $sampleScans

  # Read-only preview planning on sampled bench-root file paths.
  $previewRecords = @()
  $pathCount = $collectedPaths.Count
  if ($pathCount -gt 0) {
    $sizes = New-Object System.Collections.Generic.List[int]
    foreach ($candidate in @(100, 500, 1000)) {
      if ($candidate -le $pathCount) { $sizes.Add($candidate) }
    }
    if ($sizes.Count -eq 0 -or $sizes[$sizes.Count - 1] -lt $pathCount) {
      if ($pathCount -le 1000) { $sizes.Add($pathCount) }
    }
    $uniqueSizes = @($sizes | Sort-Object -Unique)
    foreach ($n in $uniqueSizes) {
      $subset = @($collectedPaths | Select-Object -First $n)
      $res = Invoke-PreviewPhase -Name ("hub.preview:" + $n) -TargetLabel "sampled bench-root paths" -Paths $subset -Pattern '^[0-9]{2,5}[-_ ]+' -TimeoutSec 300
      $previewRecords += $res.phase
      if ($res.ok) {
        $s = $res.phase.summary
        Write-Host ("Hub preview (" + $n + " sampled paths): ready=" + $s.ready + " unchanged=" + $s.unchanged +
                    " conflict=" + $s.conflict + " error=" + $s.error + " elapsed=" + $res.phase.elapsed_ms + " ms")
      } else {
        $errors.Add("hub preview (" + $n + " paths) failed: " + $res.error)
        Write-Host ("Hub preview (" + $n + " paths) failed: " + $res.error)
      }
    }
  } else {
    $hubPhases["notes"] += "no sampled file paths were collected; read-only preview planning was skipped"
  }
  $hubPhases["preview_planning"] = $previewRecords
  $hubPhases["notes"] += "Hub fs/list and fs/scan filter hidden/system entries and do not descend into reparse points; counts can be lower than the native enumeration."

  $hubInfo["memory"] = [ordered]@{
    after_read_only = Get-ProcessMetrics $script:HubProcessId
  }
}

# ---------------------------------------------------------------------------
# 4. Synthetic execution benchmark (rename / copy / undo)
# ---------------------------------------------------------------------------

$execution = [ordered]@{
  performed = $false
  synthetic_root = $script:SynthRoot
  note = "All rename/copy/undo operations run only under the synthetic temp root. The bench root is never modified."
  datasets = @()
  scenarios = @()
  verification = @()
  memory = $null
  skipped = @()
}

if ($SkipSynthetic) {
  $execution["skipped"] += "SkipSynthetic was specified"
} elseif (-not $script:HubAlive) {
  $execution["skipped"] += "dedicated Hub is not available"
  if (-not $SkipHub) { $errors.Add("synthetic execution skipped: dedicated Hub is not available") }
} else {
  Write-Step "Synthetic execution benchmark"
  $execution["performed"] = $true
  [System.IO.Directory]::CreateDirectory($script:SynthRoot) | Out-Null
  $pattern = '^[0-9]{5}-'
  $scenarios = New-Object System.Collections.Generic.List[object]
  $verification = New-Object System.Collections.Generic.List[object]
  $datasets = New-Object System.Collections.Generic.List[object]
  $hubStopped = $false

  $counts = @($SyntheticCounts -split '[,\s;]+' | Where-Object { $_ -match '^\d+$' } |
              ForEach-Object { [int]$_ } | Sort-Object -Unique)
  if ($counts.Count -eq 0) {
    $errors.Add("no valid synthetic counts were parsed from -SyntheticCounts")
    $counts = @(1000)
  }
  foreach ($count in $counts) {
    if ($hubStopped) {
      $execution["skipped"] += ("dataset " + $count + " skipped after Hub timeout/stop")
      break
    }
    $datasetName = ("{0}k" -f ([int]($count / 1000)))
    if ($count -lt 1000) { $datasetName = [string]$count }
    $datasetDir = Join-Path $script:SynthRoot ("set-" + $datasetName)
    Write-Host ("Generating " + $count + " synthetic files in " + $datasetDir + " ...")
    $genMs = New-SyntheticFiles -Directory $datasetDir -Count $count
    $datasets.Add([ordered]@{
      name = $datasetName
      count = $count
      directory = $datasetDir
      generate_ms = $genMs
      generate_files_per_sec = if ($genMs -gt 0) { [math]::Round($count / ($genMs / 1000.0), 1) } else { $null }
    })
    Write-Host ("Generated " + $count + " files in " + $genMs + " ms")

    # --- inplace rename: preview -> apply -> verify -> undo -> verify ---
    $paths = @([System.IO.Directory]::GetFiles($datasetDir) | Sort-Object)
    $preview = Invoke-PreviewPhase -Name ("preview:" + $datasetName + ":inplace") -TargetLabel ("synthetic:" + $datasetName) `
      -Paths $paths -Pattern $pattern -TimeoutSec $SyntheticPhaseTimeoutSec -Synthetic
    $scenarios.Add($preview.phase)
    if ($preview.phase.timed_out) {
      $errors.Add("preview timed out for dataset " + $datasetName)
      $execution["skipped"] += ("apply/undo for dataset " + $datasetName + " skipped after preview timeout")
      Stop-DedicatedHub
      $hubStopped = $true
      continue
    }
    if (-not $preview.ok) {
      $errors.Add("preview failed for dataset " + $datasetName + ": " + $preview.error)
      $execution["skipped"] += ("apply/undo for dataset " + $datasetName + " skipped after preview failure")
      continue
    }
    Write-Host ("preview " + $datasetName + ": " + $preview.phase.elapsed_ms + " ms, ready=" + $preview.phase.summary.ready)

    $apply = Invoke-SyntheticApply -Name ("apply:" + $datasetName + ":inplace") -Dataset $datasetName -Directory $datasetDir `
      -Count $count -Mode "inplace" -OutputDir "" -Pattern $pattern -TimeoutSec $SyntheticPhaseTimeoutSec
    $scenarios.Add($apply.phase)
    if ($apply.phase.timed_out) {
      $errors.Add("apply timed out for dataset " + $datasetName + " after " + $SyntheticPhaseTimeoutSec + " s")
      $execution["skipped"] += ("undo for dataset " + $datasetName + " skipped after apply timeout")
      $countsAfter = Get-DatasetCounts -Directory $datasetDir -Count $count
      $verification.Add([ordered]@{
        check = "apply:" + $datasetName + ":inplace:partial"
        expected = "old=" + $count + ", new=0"
        actual = "old=" + $countsAfter.old_pattern + ", new=" + $countsAfter.new_pattern
        passed = $false
        note = "apply timed out; Hub was stopped; partial state observed"
      })
      Stop-DedicatedHub
      $hubStopped = $true
      continue
    }
    if (-not $apply.ok) {
      $errors.Add("apply failed for dataset " + $datasetName + ": " + $apply.error)
      $execution["skipped"] += ("undo for dataset " + $datasetName + " skipped after apply failure")
      continue
    }
    $afterApply = Get-DatasetCounts -Directory $datasetDir -Count $count
    $applyPassed = ($afterApply.old_pattern -eq 0) -and ($afterApply.new_pattern -eq $count) -and ($apply.phase.state -eq "succeeded")
    $verification.Add([ordered]@{
      check = "apply:" + $datasetName + ":inplace"
      expected = "old=0, new=" + $count + ", state=succeeded"
      actual = "old=" + $afterApply.old_pattern + ", new=" + $afterApply.new_pattern + ", state=" + $apply.phase.state
      passed = $applyPassed
    })
    Write-Host ("apply " + $datasetName + ": " + $apply.phase.elapsed_ms + " ms, state=" + $apply.phase.state +
                ", done=" + $apply.phase.summary.done)

    if (-not $apply.phase.job_id) {
      $errors.Add("apply returned no job id for dataset " + $datasetName)
      continue
    }
    $undo = Invoke-SyntheticUndo -Name ("undo:" + $datasetName + ":inplace") -Dataset $datasetName -JobId $apply.phase.job_id `
      -Count $count -TimeoutSec $SyntheticPhaseTimeoutSec
    $scenarios.Add($undo.phase)
    if ($undo.phase.timed_out) {
      $errors.Add("undo timed out for dataset " + $datasetName + " after " + $SyntheticPhaseTimeoutSec + " s")
      Stop-DedicatedHub
      $hubStopped = $true
      continue
    }
    if (-not $undo.ok) {
      $errors.Add("undo failed for dataset " + $datasetName + ": " + $undo.error)
      continue
    }
    $afterUndo = Get-DatasetCounts -Directory $datasetDir -Count $count
    $undoPassed = ($afterUndo.old_pattern -eq $count) -and ($afterUndo.new_pattern -eq 0) -and ($undo.phase.state -eq "undone")
    $verification.Add([ordered]@{
      check = "undo:" + $datasetName + ":inplace"
      expected = "old=" + $count + ", new=0, state=undone"
      actual = "old=" + $afterUndo.old_pattern + ", new=" + $afterUndo.new_pattern + ", state=" + $undo.phase.state
      passed = $undoPassed
    })
    Write-Host ("undo " + $datasetName + ": " + $undo.phase.elapsed_ms + " ms, state=" + $undo.phase.state +
                ", undone=" + $undo.phase.summary.undone)

    # --- copy scenario on the smallest dataset (unless -SkipCopy) ---
    if ((-not $SkipCopy) -and ($count -eq $counts[0]) -and (-not $hubStopped)) {
      $copyOutDir = Join-Path $script:SynthRoot ("copy-out-" + $datasetName)
      $copyApply = Invoke-SyntheticApply -Name ("apply:" + $datasetName + ":copy") -Dataset $datasetName -Directory $datasetDir `
        -Count $count -Mode "copy" -OutputDir $copyOutDir -Pattern $pattern -TimeoutSec $SyntheticPhaseTimeoutSec
      $scenarios.Add($copyApply.phase)
      if ($copyApply.phase.timed_out) {
        $errors.Add("copy apply timed out for dataset " + $datasetName)
        $execution["skipped"] += ("copy undo for dataset " + $datasetName + " skipped after timeout")
        Stop-DedicatedHub
        $hubStopped = $true
      } elseif (-not $copyApply.ok) {
        $errors.Add("copy apply failed for dataset " + $datasetName + ": " + $copyApply.error)
      } else {
        $sourceAfterCopy = Get-DatasetCounts -Directory $datasetDir -Count $count
        $outAfterCopy = Get-DatasetCounts -Directory $copyOutDir -Count $count
        $copyPassed = ($sourceAfterCopy.old_pattern -eq $count) -and ($outAfterCopy.new_pattern -eq $count) -and ($copyApply.phase.state -eq "succeeded")
        $verification.Add([ordered]@{
          check = "apply:" + $datasetName + ":copy"
          expected = "source old=" + $count + ", copy new=" + $count + ", state=succeeded"
          actual = "source old=" + $sourceAfterCopy.old_pattern + ", copy new=" + $outAfterCopy.new_pattern + ", state=" + $copyApply.phase.state
          passed = $copyPassed
        })
        Write-Host ("apply " + $datasetName + " copy: " + $copyApply.phase.elapsed_ms + " ms, state=" + $copyApply.phase.state)
        if ($copyApply.phase.job_id) {
          $copyUndo = Invoke-SyntheticUndo -Name ("undo:" + $datasetName + ":copy") -Dataset $datasetName -JobId $copyApply.phase.job_id `
            -Count $count -TimeoutSec $SyntheticPhaseTimeoutSec
          $scenarios.Add($copyUndo.phase)
          if ($copyUndo.phase.timed_out) {
            $errors.Add("copy undo timed out for dataset " + $datasetName)
            Stop-DedicatedHub
            $hubStopped = $true
          } elseif (-not $copyUndo.ok) {
            $errors.Add("copy undo failed for dataset " + $datasetName + ": " + $copyUndo.error)
          } else {
            $sourceAfterUndo = Get-DatasetCounts -Directory $datasetDir -Count $count
            $outAfterUndo = Get-DatasetCounts -Directory $copyOutDir -Count $count
            $copyUndoPassed = ($sourceAfterUndo.old_pattern -eq $count) -and ($outAfterUndo.new_pattern -eq 0) -and ($copyUndo.phase.state -eq "undone")
            $verification.Add([ordered]@{
              check = "undo:" + $datasetName + ":copy"
              expected = "source old=" + $count + ", copy new=0, state=undone"
              actual = "source old=" + $sourceAfterUndo.old_pattern + ", copy new=" + $outAfterUndo.new_pattern + ", state=" + $copyUndo.phase.state
              passed = $copyUndoPassed
            })
            Write-Host ("undo " + $datasetName + " copy: " + $copyUndo.phase.elapsed_ms + " ms, state=" + $copyUndo.phase.state)
          }
        }
      }
    }
  }

  $execution["datasets"] = $datasets.ToArray()
  $execution["scenarios"] = $scenarios.ToArray()
  $execution["verification"] = $verification.ToArray()
}

# ---------------------------------------------------------------------------
# 4b. Round 3: paged/first-batch preview scale, CLI preview, Hub scan, cancel
#     summary and 1M synthetic path-list stress
# ---------------------------------------------------------------------------

$scalePreviews = @()
$cliPreviews = @()
$scaleScans = @()
$cancelTests = @()
$pathStress = @()
$scalePattern = '^[0-9]{5,6}-'
$scaleCounts = @($ScalePreviewCounts -split '[,\s;]+' | Where-Object { $_ -match '^\d+$' } |
                  ForEach-Object { [int]$_ } | Sort-Object -Unique)
$cancelCounts = @()
if (-not [string]::IsNullOrWhiteSpace($CancelTestCounts)) {
  $cancelCounts = @($CancelTestCounts -split '[,\s;]+' | Where-Object { $_ -match '^\d+$' } |
                    ForEach-Object { [int]$_ } | Sort-Object -Unique)
} elseif ($CancelTestCount -gt 0) {
  $cancelCounts = @([int]$CancelTestCount)
}
$scaleLayout = if ($ScaleLayout -eq "multi") { "multi" } else { "single" }

if ($script:HubAlive -and (($scaleCounts.Count + $cancelCounts.Count) -gt 0)) {
  Initialize-RhBenchFs
  Write-Step "Large-list paged preview / CLI preview / cancel summary benchmark"
  $allCounts = @(@($scaleCounts) + @($cancelCounts) | Sort-Object -Unique)
  foreach ($count in $allCounts) {
    if (-not $script:HubAlive) { break }
    $wantPreview = $scaleCounts -contains $count
    $wantCancel = $cancelCounts -contains $count
    $datasetDir = Join-Path $script:SynthRoot ("scale-" + $count)
    Write-Host ("Generating " + $count + " files (layout=" + $scaleLayout + ") in " + $datasetDir + " ...")
    $ds = New-ScaleDataset -Root $datasetDir -Count $count -Layout $scaleLayout -MultiDirs $ScaleMultiDirs
    Write-Host ("Generated " + $ds.files + " files in " + $ds.generate_ms + " ms (dirs=" + $ds.dirs +
                ", free " + (Fmt-Bytes ([double]$ds.free_before)) + " -> " + (Fmt-Bytes ([double]$ds.free_after)) + ")")
    $paths = @(Get-ScalePaths -Root $datasetDir -Layout $ds.layout)
    $genMs = [long]$ds.generate_ms
    $diskUsed = if ($null -ne $ds.free_before -and $null -ne $ds.free_after) { [long]($ds.free_before - $ds.free_after) } else { $null }

    if ($wantPreview) {
      # 8 MiB payload probe: send the whole path list as one body when it is
      # larger than the Hub limit; records the rejection that forces batching.
      $probe = $null
      if ($count -ge 200000) {
        $probeBody = New-PlanBody -Paths $paths -Pattern $scalePattern
        $probeFile = Join-Path $script:RunRoot ("payload-probe-" + $count + ".body.json")
        [System.IO.File]::WriteAllText($probeFile, $probeBody, (New-Object System.Text.UTF8Encoding($false)))
        $probeBytes = (Get-Item -LiteralPath $probeFile).Length
        $probeRaw = Invoke-HubRawRequest -Method "POST" -PathAndQuery "/api/v1/preview" -BodyFile $probeFile -TimeoutSec 120
        $probe = [ordered]@{
          request_bytes = $probeBytes
          ok = $probeRaw.ok
          http_status = $probeRaw.http_status
          wall_ms = $probeRaw.wall_ms
          error = $probeRaw.error
          note = "single preview request carrying the full path list; the Hub payload limit is 8 MiB (and ParseRequest caps paths at 100000), so this is rejected and the client must batch/paginate."
        }
        try { Remove-Item -LiteralPath $probeFile -Force -ErrorAction SilentlyContinue } catch {}
        Write-Host ("payload probe " + $count + ": body=" + (Fmt-Bytes ([double]$probeBytes)) + ", ok=" + [string]$probe.ok +
                    ", http=" + [string]$probe.http_status + ", error=" + [string]$probe.error)
      }
      $paged = Invoke-PagedPreview -Name ([string]$count) -DatasetLabel ("synthetic:scale-" + $count) -Paths $paths -Pattern $scalePattern -Layout $ds.layout -BatchSize $ScaleBatchSize -FirstBatchSize $ScaleFirstBatchSize -PageSize $ScalePreviewPageSize -TimeoutSec $SyntheticPhaseTimeoutSec -GenerateMs $genMs -DiskFreeBefore ([long]$ds.free_before) -DiskFreeAfterGenerate ([long]$ds.free_after) -DatasetDirs $ds.dirs
      $paged["disk_used_bytes"] = $diskUsed
      $paged["payload_limit_probe"] = $probe
      $scalePreviews += $paged
      if ($paged.ok) {
        Write-Host ("paged preview " + $count + ": first_batch=" + [string]$paged.first_batch_wall_ms + " ms, total=" + [string]$paged.total_wall_ms +
                    " ms, requests=" + [string]$paged.request_count + ", response_total=" + (Fmt-Bytes ([double]$paged.response_bytes_total)) +
                    ", summary=" + (Format-Summary $paged.summary))
      } else {
        $errors.Add("paged preview failed for " + $count + ": " + [string]$paged.error)
        Write-Host ("paged preview failed for " + $count + ": " + [string]$paged.error)
      }
      # Hub recursive scan over the same dataset (bounded by -ScaleScanLimit).
      $scanQuery = "/api/v1/fs/scan?path=" + [uri]::EscapeDataString($datasetDir) + "&recursive=1&include_files=1&include_dirs=1&limit=" + $ScaleScanLimit
      $scanRes = Invoke-HubGetPhase -Name ("scale.scan:" + $count) -Kind "fs_scan" -QueryPath $scanQuery -TargetPath ("synthetic:scale-" + $count) -TimeoutSec 300
      $scanRes.phase["dataset_dirs"] = $ds.dirs
      $scanRes.phase["layout"] = $ds.layout
      $scanRes.phase["generate_ms"] = $genMs
      $scanRes.phase["disk_used_bytes"] = $diskUsed
      $scaleScans += $scanRes.phase
      if ($scanRes.ok) {
        Write-Host ("Hub scan " + $count + " (limit " + $ScaleScanLimit + "): entries=" + [string]$scanRes.phase.entry_count +
                    " has_more=" + [string]$scanRes.phase.has_more + " elapsed=" + [string]$scanRes.phase.elapsed_ms + " ms")
      } else {
        $errors.Add("Hub scale scan failed for " + $count + ": " + $scanRes.error)
      }
      if ($ScaleCliPreview) {
        $cli = Invoke-CliPreview -Name ([string]$count) -TargetLabel ("synthetic:scale-" + $count) -Paths $paths -Pattern $scalePattern -Layout $ds.layout -GenerateMs $genMs -TimeoutSec 1800
        $cli["disk_used_bytes"] = $diskUsed
        $cliPreviews += $cli
        if ($cli.ok) {
          Write-Host ("CLI preview " + $count + ": wall=" + [string]$cli.wall_ms + " ms, peak_ws=" + (Fmt-Bytes ([double]$cli.peak_working_set_bytes)) +
                      ", stdout=" + (Fmt-Bytes ([double]$cli.stdout_bytes)) + ", summary=" + (Format-Summary $cli.summary))
        } else {
          $errors.Add("CLI preview failed for " + $count + ": " + [string]$cli.error)
        }
      }
    }
    if ($wantCancel) {
      $cancel = Invoke-CancelCase -Count $count -DatasetDir $datasetDir -Layout $ds.layout -GenerateMs $genMs -Pattern $scalePattern
      $cancelTests += $cancel
      if ($cancel.Contains("cancel_wall_ms")) {
        Write-Host ("cancel " + $count + ": response=" + [string]$cancel.cancel_wall_ms + " ms, bytes=" + [string]$cancel.cancel_response_bytes +
                    ", state=" + [string]$cancel.cancel_state + ", final=" + [string]$cancel.final_state +
                    ", summary=" + (Format-Summary $cancel.summary) + ", passed=" + [string]$cancel.passed)
        if ($cancel.full_response_compare) {
          Write-Host ("  legacy full job response: " + [string]$cancel.full_response_compare.wall_ms + " ms, " +
                      (Fmt-Bytes ([double]$cancel.full_response_compare.response_bytes)))
        }
      }
      if (-not $cancel.passed) {
        $errors.Add("cancel test for " + $count + " failed: cancel_within_2s=" + [string]$cancel.cancel_within_2s +
                    ", under_1mb=" + [string]$cancel.cancel_response_under_1mb + ", final_state=" + [string]$cancel.final_state)
      }
    }
    if (-not $KeepSynthetic) {
      $delSw = [System.Diagnostics.Stopwatch]::StartNew()
      $delMs = Remove-ScaleDataset -Root $datasetDir
      $delSw.Stop()
      Write-Host ("Removed " + $count + " synthetic files in " + [string]$delMs + " ms")
    }
  }
} elseif (($scaleCounts.Count + $cancelCounts.Count) -gt 0) {
  $warnings.Add("scale/cancel counts were requested but the dedicated Hub is not alive")
}

# ---------------------------------------------------------------------------
# 4c. Synthetic path-list stress (non-existent paths, no files created).
#     The Hub caps one request at 100000 paths and 8 MiB, so a 1M path list is
#     measured as batches (100k for CLI/HTTP); this isolates parse + plan +
#     memory scaling without creating 1M files.
# ---------------------------------------------------------------------------

if ($script:HubAlive -and $ScalePathStress) {
  Write-Step "Synthetic path-list stress (non-existent paths)"
  $stressBase = if ($PathStressRoot) { $PathStressRoot } else { Join-Path $script:SynthRoot "missing" }
  $stressBase = [System.IO.Path]::GetFullPath($stressBase).TrimEnd('\')
  if (Test-PathUnderRoot $stressBase $script:BenchRoot) {
    $warnings.Add("PathStressRoot overlapped the read-only bench root; using the synthetic root instead")
    $stressBase = [System.IO.Path]::GetFullPath((Join-Path $script:SynthRoot "missing")).TrimEnd('\')
  }
  $stressCount = $PathStressCount
  Write-Host ("Building " + $stressCount + " non-existent paths under " + $stressBase + " ...")
  $buildSw = [System.Diagnostics.Stopwatch]::StartNew()
  $stressPaths = New-Object string[] $stressCount
  for ($i = 1; $i -le $stressCount; $i++) {
    $stressPaths[$i - 1] = $stressBase + "\" + ("{0:D6}-item-{0:D6}.txt" -f $i)
  }
  $buildSw.Stop()
  $buildMs = [long]$buildSw.ElapsedMilliseconds
  Write-Host ("Path list built in " + $buildMs + " ms")
  $stressLabel = "synthetic-missing:" + $stressCount
  $stressBatch = 100000
  $stressBatchCount = [int][math]::Ceiling($stressCount / $stressBatch)

  # CLI: one invocation per batch (the 100000-path cap forbids a single 1M call).
  $cliTotalWall = [long]0; $cliPeakWs = [long]0; $cliStdoutBytes = [long]0
  $cliReady = 0; $cliConflict = 0; $cliError = 0; $cliUnchanged = 0; $cliSkipped = 0
  $cliOk = $true; $cliErrorText = $null; $cliBatches = @()
  for ($b = 0; $b -lt $stressBatchCount; $b++) {
    $batchStart = $b * $stressBatch
    $batchLen = [math]::Min($stressBatch, $stressCount - $batchStart)
    $batchPaths = New-Object string[] $batchLen
    [Array]::Copy($stressPaths, $batchStart, $batchPaths, 0, $batchLen)
    $one = Invoke-CliPreview -Name ("stress-" + $stressCount + "-b" + $b) -TargetLabel $stressLabel -Paths $batchPaths -Pattern $scalePattern -Layout "missing" -GenerateMs $buildMs -TimeoutSec 1800
    $cliBatches += $one
    $cliTotalWall += [long]$one.wall_ms
    if ($one.peak_working_set_bytes -gt $cliPeakWs) { $cliPeakWs = [long]$one.peak_working_set_bytes }
    $cliStdoutBytes += [long]$one.stdout_bytes
    if ($one.summary) {
      $cliReady += [int]$one.summary.ready
      $cliConflict += [int]$one.summary.conflict
      $cliError += [int]$one.summary.error
      $cliUnchanged += [int]$one.summary.unchanged
      $cliSkipped += [int]$one.summary.skipped
    }
    if (-not $one.ok) { $cliOk = $false; $cliErrorText = "batch " + $b + ": " + [string]$one.error }
    if ($b -eq 0) {
      Write-Host ("stress CLI batch 0 (" + $batchLen + " paths): wall=" + [string]$one.wall_ms + " ms, peak_ws=" +
                  (Fmt-Bytes ([double]$one.peak_working_set_bytes)) + ", summary=" + (Format-Summary $one.summary))
    }
  }
  $cliPhase = [ordered]@{
    name = ("stress.cli:" + $stressCount)
    kind = "path_stress_cli"
    target = $stressLabel
    layout = "missing"
    item_count = $stressCount
    batches = $stressBatchCount
    batch_size = $stressBatch
    path_build_ms = $buildMs
    wall_ms = $cliTotalWall
    peak_working_set_bytes = $cliPeakWs
    stdout_bytes = $cliStdoutBytes
    summary = [ordered]@{ ready = $cliReady; conflict = $cliConflict; error = $cliError; unchanged = $cliUnchanged; skipped = $cliSkipped }
    ok = $cliOk
    error = $cliErrorText
    note = "non-existent paths: measures JSON request build/parse + per-item failed identity checks + plan memory; no directory scan. 1M paths need 10 x 100k invocations because ParseRequest caps one request at 100000 paths."
    batches_detail = $cliBatches
  }
  $pathStress += $cliPhase
  if ($cliOk) {
    Write-Host ("stress CLI " + $stressCount + ": total_wall=" + $cliTotalWall + " ms (" + $stressBatchCount + " batches), peak_ws=" +
                (Fmt-Bytes ([double]$cliPeakWs)) + ", summary=" + (Format-Summary $cliPhase.summary))
  } else {
    $errors.Add("path stress CLI failed: " + [string]$cliErrorText)
  }

  # HTTP: paged preview over 100k-path batches (each body under the 8 MiB limit).
  $paged = Invoke-PagedPreview -Name ("stress-" + $stressCount) -DatasetLabel $stressLabel -Paths $stressPaths -Pattern $scalePattern -Layout "missing" -BatchSize $stressBatch -FirstBatchSize $ScaleFirstBatchSize -PageSize 25000 -TimeoutSec 900 -GenerateMs $buildMs -DatasetDirs 0
  $paged["kind"] = "path_stress_http_paged"
  $paged["note"] = "1M non-existent paths via HTTP: 10 batches x 100k paths (under 100000-path cap and 8 MiB body limit), each planned through offset/limit pages (first batch 300 rows, then 25000-row pages)."
  $pathStress += $paged
  if ($paged.ok) {
    Write-Host ("stress HTTP paged " + $stressCount + ": first_batch=" + [string]$paged.first_batch_wall_ms + " ms, total=" + [string]$paged.total_wall_ms +
                " ms, requests=" + [string]$paged.request_count + ", response_total=" + (Fmt-Bytes ([double]$paged.response_bytes_total)) +
                ", summary=" + (Format-Summary $paged.summary))
  } else {
    $errors.Add("path stress HTTP failed: " + [string]$paged.error)
  }
}

$hubMetricsEnd = $null
if ($script:HubAlive) { $hubMetricsEnd = Get-ProcessMetrics $script:HubProcessId }

# Stop poller and hub, then analyze memory.
Stop-WsPoller
$hubPeak = $null
if ($script:HubProcessId -gt 0) {
  $proc = Get-Process -Id $script:HubProcessId -ErrorAction SilentlyContinue
  if ($proc) { $hubPeak = [long]$proc.PeakWorkingSet64 }
}
Stop-DedicatedHub

$wsSamples = @($script:WsSamples)
$wsPeak = $null
if ($wsSamples.Count -gt 0) {
  foreach ($s in $wsSamples) { if ($null -eq $wsPeak -or $s.ws -gt $wsPeak) { $wsPeak = $s.ws } }
}
foreach ($phase in $script:PhaseRecords) {
  Set-PhaseMemory -Phase $phase -Samples $wsSamples
}

$hubInfo["stdout_log_bytes"] = if ($script:HubStdOut -and (Test-Path -LiteralPath $script:HubStdOut)) { (Get-Item -LiteralPath $script:HubStdOut).Length } else { $null }
$hubInfo["stderr_log_bytes"] = if ($script:HubStdErr -and (Test-Path -LiteralPath $script:HubStdErr)) { (Get-Item -LiteralPath $script:HubStdErr).Length } else { $null }
$hubInfo["memory"] = [ordered]@{
  baseline = if ($hubInfo["memory"] -and $hubInfo["memory"].Contains("baseline")) { $hubInfo["memory"]["baseline"] } else { $null }
  after_read_only = if ($hubInfo["memory"] -and $hubInfo["memory"].Contains("after_read_only")) { $hubInfo["memory"]["after_read_only"] } else { $null }
  after_execution = $hubMetricsEnd
  os_peak_working_set_bytes = $hubPeak
  sampled_peak_working_set_bytes = $wsPeak
  poll_interval_ms = 200
  sample_count = $wsSamples.Count
  note = "os_peak_working_set_bytes is the OS lifetime peak (Get-Process PeakWorkingSet64); per-phase values are 200 ms samples."
}
$execution["memory"] = $hubInfo["memory"]

# ---------------------------------------------------------------------------
# 5. Cleanup temp/synthetic data
# ---------------------------------------------------------------------------

$cleanup = [ordered]@{
  synthetic_root = $script:SynthRoot
  kept = $false
  removed = $false
  error = $null
}
if ($KeepSynthetic) {
  $cleanup["kept"] = $true
  $warnings.Add("synthetic root kept at " + $script:RunRoot)
} else {
  try {
    if (Test-Path -LiteralPath $script:RunRoot) {
      Remove-Item -LiteralPath $script:RunRoot -Recurse -Force -ErrorAction Stop
      $cleanup["removed"] = $true
    }
  } catch {
    $cleanup["error"] = $_.Exception.Message
    $warnings.Add("could not remove temp root " + $script:RunRoot + ": " + $_.Exception.Message)
  }
}
$execution["cleanup"] = $cleanup

# ---------------------------------------------------------------------------
# 6. Build report
# ---------------------------------------------------------------------------

$status = "completed"
if ($errors.Count -gt 0) { $status = "completed_with_errors" }

$parameters = [ordered]@{
  bench_root = $script:BenchRoot
  shallow_depth = $ShallowDepth
  shallow_cap = $ShallowCap
  shallow_time_budget_s = $ShallowTimeBudgetSec
  probe_cap = $ProbeCap
  probe_time_budget_s = $ProbeTimeBudgetSec
  sample_cap = $SampleCap
  sample_time_budget_s = $SampleTimeBudgetSec
  hub_scan_limit = $HubScanLimit
  sample_dirs_explicit = @($explicitSamples)
  synthetic_counts = @($SyntheticCounts -split '[,\s;]+' | Where-Object { $_ -match '^\d+$' } | ForEach-Object { [int]$_ } | Sort-Object -Unique)
  preview_sample_max = $PreviewSampleMax
  synthetic_phase_timeout_s = $SyntheticPhaseTimeoutSec
  scale_preview_counts = @($ScalePreviewCounts -split '[,\s;]+' | Where-Object { $_ -match '^\d+$' } | ForEach-Object { [int]$_ } | Sort-Object -Unique)
  cancel_test_count = $CancelTestCount
  cancel_test_counts = @($cancelCounts)
  cancel_delay_ms = $CancelDelayMs
  cancel_timeout_s = $CancelTimeoutSec
  cancel_full_compare = [bool]$CancelFullCompare
  scale_layout = $scaleLayout
  scale_multi_dirs = $ScaleMultiDirs
  scale_batch_size = $ScaleBatchSize
  scale_first_batch_size = $ScaleFirstBatchSize
  scale_preview_page_size = $ScalePreviewPageSize
  scale_scan_limit = $ScaleScanLimit
  scale_cli_preview = [bool]$ScaleCliPreview
  scale_path_stress = [bool]$ScalePathStress
  path_stress_count = $PathStressCount
  path_stress_root = $PathStressRoot
  skip_hub = [bool]$SkipHub
  skip_read_only = [bool]$SkipReadOnly
  skip_synthetic = [bool]$SkipSynthetic
  skip_full_probe = [bool]$SkipFullProbe
  skip_copy = [bool]$SkipCopy
  quick = [bool]$Quick
  keep_synthetic = [bool]$KeepSynthetic
  no_latest = [bool]$NoLatest
}

$readOnly = [ordered]@{
  bench_root = $script:BenchRoot
  performed = $readOnlyPerformed
  native = [ordered]@{
    root_listing = $rootListing
    shallow_tree = $shallow
    bounded_full_probe = $fullProbe
    sample_selection = [ordered]@{
      method = $sampleSelection.method
      elapsed_ms = $sampleSelection.elapsed_ms
      count = @($sampleSelection.samples).Count
    }
    samples = @($sampleRecords)
    collected_preview_paths = $collectedPaths.Count
  }
  hub = $hubPhases
  notes = @(
    "All native operations only read directory entries and file metadata (size/attributes). File contents are never read.",
    "logical_mb_per_sec is logical file size from directory metadata per second; it is not physical disk read throughput.",
    "Native counts include hidden/system entries that are accessible; Hub fs/list and fs/scan filter hidden/system entries.",
    "Native enumeration skips descending into reparse points; inaccessible directories are counted as errors."
  )
}

$commands = [ordered]@{
  invocation = ('$env:RENAME_BENCH_ROOT=' + "'" + $script:BenchRoot + "'; powershell -NoProfile -ExecutionPolicy Bypass -File scripts/bench-large-dir.ps1")
  hub_start = ('rh-hub.exe --host 127.0.0.1 --port <free-port> --web-root <repo>\engine\web --data-dir <temp>\hub-data')
  read_only_endpoints = @(
    'GET /api/v1/fs/list?path=<bench-root>&limit=200',
    'GET /api/v1/fs/scan?path=<bench-root>&recursive=1&include_files=1&include_dirs=1&limit=<limit>',
    'GET /api/v1/fs/scan?path=<sample-dir>&recursive=1&include_files=1&include_dirs=1&limit=<limit>',
    'POST /api/v1/preview (paths sampled from bench root; rule: strip_prefix ^[0-9]{2,5}[-_ ]+)'
  )
  execution_endpoints = @(
    'POST /api/v1/preview (synthetic paths; rule: strip_prefix ^[0-9]{5}-)',
    'POST /api/v1/jobs (synthetic paths; inplace and copy modes)',
    'POST /api/v1/jobs/{id}/undo (synthetic jobs only)'
  )
  scale_and_cancel_endpoints = @(
    'POST /api/v1/preview?offset=<n>&limit=<n> (paged/first-batch preview; response read raw)',
    'GET /api/v1/fs/scan?path=<synthetic-dataset>&recursive=1&include_files=1&include_dirs=1&limit=<n>',
    'rh-hub.exe --cli preview --paths-file <file> --rules-file <file> --summary --data-dir <temp>',
    'POST /api/v1/jobs?summary=1 with async:true (cancel test; compact submit response)',
    'POST /api/v1/jobs/{id}/cancel (compact summary response by default; ?summary=0 = legacy full job)',
    'GET /api/v1/jobs/{id}?summary=1 (compact polling) and ?summary=0 (legacy full job)'
  )
  auth_note = "Requests carry X-RH-Token read from the served page meta tag; the token is never written to artifacts."
}

$report = [ordered]@{
  schema = "renamehub-bench/1"
  status = $status
  generated_at_local = $envInfo.generated_at_local
  generated_at_utc = $envInfo.generated_at_utc
  parameters = $parameters
  environment = $envInfo
  hub_session = $hubInfo
  read_only_benchmark = $readOnly
  execution_benchmark = $execution
  scale_previews = @($scalePreviews)
  cli_previews = @($cliPreviews)
  scale_scans = @($scaleScans)
  cancel_tests = @($cancelTests)
  path_stress = @($pathStress)
  phases = $script:PhaseRecords.ToArray()
  commands = $commands
  errors = $errors.ToArray()
  warnings = $warnings.ToArray()
  safety = [ordered]@{
    bench_root_read_only = $true
    bench_root_modified = $false
    execution_only_in_synthetic_temp = $true
    token_written_to_artifacts = $false
    file_names_recorded = $false
  }
  artifacts = [ordered]@{
    output_dir = $script:OutDir
    json = (Join-Path $script:OutDir "benchmark.json")
    markdown = (Join-Path $script:OutDir "benchmark.md")
  }
}

# ---------------------------------------------------------------------------
# 7. Render Markdown
# ---------------------------------------------------------------------------

function New-MdTable {
  param([string[]]$Headers, [object[]]$Rows)
  $lines = New-Object System.Collections.Generic.List[string]
  $lines.Add("| " + (($Headers | ForEach-Object { [string]$_ }) -join " | ") + " |")
  $sep = @()
  foreach ($h in $Headers) { $sep += "---" }
  $lines.Add("| " + ($sep -join " | ") + " |")
  foreach ($row in $Rows) {
    $cells = @()
    foreach ($c in @($row)) {
      $cells += ([string]$c).Replace("|", "\|").Replace("`r", " ").Replace("`n", " ")
    }
    $lines.Add("| " + ($cells -join " | ") + " |")
  }
  return ($lines -join "`n")
}

$md = New-Object System.Collections.Generic.List[string]
$md.Add("# RenameHub Large-Directory Benchmark")
$md.Add("")
$md.Add("- Generated (local): " + $report.generated_at_local)
$md.Add("- Generated (UTC): " + $report.generated_at_utc)
$md.Add("- Status: **" + $report.status + "**")
$md.Add("- Benchmark root (read-only): ``" + $script:BenchRoot + "``")
$md.Add("- Synthetic temp root: ``" + $script:SynthRoot + "`` (" + $(if ($cleanup.removed) { "removed after run" } elseif ($cleanup.kept) { "kept" } else { "cleanup state unknown" }) + ")")
$md.Add("- Repository HEAD: ``" + [string]$gitHead + "`` (dirty files: " + @($gitDirty).Count + ")")
$md.Add("- Hub binary: ``" + $script:HubExe + "`` sha256 ``" + [string]$hubExeInfo.sha256 + "``")
$md.Add("- Raw data: [benchmark.json](benchmark.json)")
$md.Add("")
$md.Add("> Safety: the benchmark root was accessed read-only only (directory entries, file metadata and read-only Hub endpoints).")
$md.Add("> Rename/copy/undo execution ran only under the synthetic temp root, which was verified to be outside the benchmark root.")
$md.Add("> The local Hub session token was kept in memory only; no token, credential or file name below the benchmark root is recorded.")
$md.Add("")
$md.Add("## 1. Environment")
$md.Add("")
$envRows = @(
  @("Host", [string]$envInfo.hostname),
  @("User", [string]$envInfo.user),
  @("OS", ([string]$envInfo.os_caption + " / " + [string]$envInfo.os_version + " / build " + [string]$envInfo.os_build + " / " + [string]$envInfo.os_architecture)),
  @("CPU", ([string]$envInfo.cpu_name + " / " + [string]$envInfo.cpu_cores + " cores / " + [string]$envInfo.cpu_logical_processors + " logical")),
  @("Memory", (Fmt-Bytes ([double]$envInfo.total_physical_memory_bytes) + " total, " + (Fmt-Bytes ([double]$envInfo.free_physical_memory_bytes)) + " free at start")),
  @("PowerShell", [string]$envInfo.powershell_version),
  @("Bench root", [string]$envInfo.bench_root),
  @("Bench volume", $(if ($benchVolume -and $benchVolume.Contains("file_system")) { [string]$benchVolume.drive_letter + ": " + [string]$benchVolume.file_system + ", " + (Fmt-Bytes $benchVolume.size_bytes) + " total, " + (Fmt-Bytes $benchVolume.size_remaining_bytes) + " free" } else { "n/a" })),
  @("Bench physical disk", $(if ($benchDisk -and $benchDisk.Contains("media_type")) { [string]$benchDisk.friendly_name + " / " + [string]$benchDisk.media_type + " / " + [string]$benchDisk.bus_type } else { "n/a" })),
  @("Git HEAD", ([string]$gitHead + " / " + [string]$gitSubject)),
  @("Git dirty files", [string]@($gitDirty).Count),
  @("VERSION", [string]$versionFile),
  @("Hub binary", ([string]$hubExeInfo.path + " / version " + [string]$hubExeInfo.file_version + " / " + [string]$hubExeInfo.last_write_local)),
  @("Hub binary SHA256", [string]$hubExeInfo.sha256),
  @("Existing local Hub (port 18420)", $(if ($existingHub) { "reachable: version " + [string]$existingHub.version + ", commit " + [string]$existingHub.git_commit } else { "not reachable" })),
  @("Temp dir", [string]$envInfo.temp_dir)
)
$md.Add((New-MdTable -Headers @("Item", "Value") -Rows $envRows))
$md.Add("")
if (@($gitDirty).Count -gt 0) {
  $md.Add("Dirty files at run time (from ``git status --porcelain``):")
  $md.Add("")
  foreach ($d in @($gitDirty)) { $md.Add("- ``" + [string]$d + "``") }
  $md.Add("")
}

$md.Add("## 2. Read-only benchmark on the benchmark root")
$md.Add("")
if (-not $readOnlyPerformed) {
  $md.Add("Read-only benchmark was skipped for this run (``-SkipReadOnly``). See the other benchmark run for the benchmark-root measurements.")
  $md.Add("")
} else {
$md.Add("### 2.1 Native listing and shallow tree")
$md.Add("")
$shallowRows = @()
$shallowRows += ,@("Root direct children", "direct_listing", [string]$rootListing.entries, [string]$rootListing.files, [string]$rootListing.directories, (Fmt-Bytes $rootListing.bytes), (Format-Ms $rootListing.elapsed_ms), [string]$rootListing.errors)
$shallowRows += ,@(("Shallow tree (depth <= " + $ShallowDepth + ")"), "shallow_tree", [string]$shallow.entries, [string]$shallow.files, [string]$shallow.directories, (Fmt-Bytes $shallow.bytes), (Format-Ms $shallow.elapsed_ms), [string]$shallow.errors)
if ($fullProbe) {
  $probeLabel = "Bounded full-tree probe (cap " + $ProbeCap + ", budget " + $ProbeTimeBudgetSec + " s)"
  $shallowRows += ,@($probeLabel, "recursive_tree", [string]$fullProbe.entries, [string]$fullProbe.files, [string]$fullProbe.directories, (Fmt-Bytes $fullProbe.bytes), (Format-Ms $fullProbe.elapsed_ms), [string]$fullProbe.errors)
}
$md.Add((New-MdTable -Headers @("Scope", "Operation", "Entries", "Files", "Dirs", "Logical bytes", "Elapsed", "Errors") -Rows $shallowRows))
$md.Add("")
if ($shallow.capped) {
  $md.Add("Shallow tree was capped = **true** (reason: " + [string]$shallow.cap_reason + "); the counts are a bounded sample, not a full depth-<=N total.")
  $md.Add("")
}
if ($fullProbe) {
  $md.Add("Bounded full-tree probe: capped = **" + [string]$fullProbe.capped + "**" + $(if ($fullProbe.cap_reason) { " (reason: " + [string]$fullProbe.cap_reason + ")" } else { "" }) +
          ", throughput " + (Fmt-Number $fullProbe.entries_per_sec) + " entries/s, " + (Fmt-Number $fullProbe.files_per_sec) + " files/s, " +
          (Fmt-Number $fullProbe.logical_mb_per_sec) + " MiB/s (logical).")
  $md.Add("")
}
$md.Add("Shallow tree by depth:")
$md.Add("")
$depthRows = @()
foreach ($d in @($shallow.by_depth)) {
  $depthRows += ,@([string]$d.depth, [string]$d.entries, [string]$d.files, [string]$d.directories, (Fmt-Bytes $d.bytes))
}
$md.Add((New-MdTable -Headers @("Depth", "Entries", "Files", "Dirs", "Logical bytes") -Rows $depthRows))
$md.Add("")
$md.Add("### 2.2 Sample subtree scans (native, bounded)")
$md.Add("")
$md.Add("Sample selection method: **" + $sampleSelection.method + "** (" + @($sampleSelection.samples).Count + " samples). Relative directory paths are recorded for reproducibility; no file names are recorded.")
$md.Add("")
$sampleRows = @()
foreach ($s in @($sampleRecords)) {
  $sampleRows += ,@(
    [string]$s.label,
    [string]$s.relative_path,
    [string]$s.selected_by,
    [string]$s.entries,
    [string]$s.files,
    [string]$s.directories,
    (Fmt-Bytes $s.bytes),
    (Format-Ms $s.elapsed_ms),
    ([string]$s.files_per_sec + " / " + [string]$s.logical_mb_per_sec + " MiB/s"),
    ([string]$s.errors + " / capped=" + [string]$s.capped + $(if ($s.cap_reason) { " (" + [string]$s.cap_reason + ")" } else { "" }))
  )
}
$md.Add((New-MdTable -Headers @("Label", "Relative path", "Selected by", "Entries", "Files", "Dirs", "Logical bytes", "Elapsed", "Files/s / MiB/s", "Errors / capped") -Rows $sampleRows))
$md.Add("")

$md.Add("### 2.3 Hub API read-only phases")
$md.Add("")
if ($hubInfo.started) {
  $md.Add("Dedicated Hub session: ``" + [string]$hubInfo.base_url + "`` (pid " + [string]$hubInfo.pid + ", health version " + [string]$hubInfo.health.version +
          ", commit " + [string]$hubInfo.health.git_commit + ", data dir under temp root, stdout log " + [string]$hubInfo.stdout_log_bytes + " B / stderr log " + [string]$hubInfo.stderr_log_bytes + " B; logs were not copied to artifacts).")
} elseif ($hubInfo.error) {
  $md.Add("Dedicated Hub session could not be started: " + [string]$hubInfo.error)
} else {
  $md.Add("Dedicated Hub session was skipped.")
}
$md.Add("")
$hubRows = @()
if ($hubPhases.root_list) {
  $h = $hubPhases.root_list
  $hubRows += ,@("fs/list root", [string]$h.target, [string]$h.entry_count, [string]$h.files, [string]$h.directories, [string]$h.has_more, (Format-Ms $h.elapsed_ms), (Format-Ms $h.total_ms), (Fmt-Bytes ([double]$h.response_bytes)), [string]$h.http_status)
}
if ($hubPhases.root_scan_prefix) {
  $h = $hubPhases.root_scan_prefix
  $hubRows += ,@(("fs/scan root (limit " + $HubScanLimit + ")"), [string]$h.target, [string]$h.entry_count, [string]$h.files, [string]$h.directories, [string]$h.has_more, (Format-Ms $h.elapsed_ms), (Format-Ms $h.total_ms), (Fmt-Bytes ([double]$h.response_bytes)), [string]$h.http_status)
}
foreach ($h in @($hubPhases.sample_scans)) {
  if ($null -eq $h) { continue }
  $hubRows += ,@("fs/scan sample", [string]$h.target, [string]$h.entry_count, [string]$h.files, [string]$h.directories, [string]$h.has_more, (Format-Ms $h.elapsed_ms), (Format-Ms $h.total_ms), (Fmt-Bytes ([double]$h.response_bytes)), [string]$h.http_status)
}
if ($hubRows.Count -gt 0) {
  $md.Add((New-MdTable -Headers @("Phase", "Target", "Entries", "Files", "Dirs", "has_more", "HTTP+download", "Total incl. parse", "Response", "HTTP") -Rows $hubRows))
} else {
  $md.Add("No Hub read-only phases were executed.")
}
$md.Add("")

$md.Add("### 2.4 Read-only preview planning on sampled bench-root paths")
$md.Add("")
if (@($hubPhases.preview_planning).Count -gt 0) {
  $pvRows = @()
  foreach ($p in @($hubPhases.preview_planning)) {
  $pvRows += ,@(
      [string]$p.item_count,
      (Format-Ms $p.elapsed_ms),
      (Format-Ms $p.http_ms),
      (Format-Ms $p.parse_ms),
      (Format-Ms $p.request_build_ms),
      (Fmt-Bytes ([double]$p.response_bytes)),
      (Format-Summary $p.summary),
      [string]$p.ok
    )
  }
  $md.Add((New-MdTable -Headers @("Sampled paths", "Elapsed", "HTTP", "Parse", "Body build", "Response", "Summary", "OK") -Rows $pvRows))
} else {
  $md.Add("No read-only preview planning phases were executed.")
}
$md.Add("")
$md.Add("Read-only preview uses rule ``strip_prefix`` with pattern ``^[0-9]{2,5}[-_ ]+``; files that do not match stay unchanged. No apply/undo is ever invoked against the benchmark root.")
$md.Add("")
}

$md.Add("## 3. Synthetic execution benchmark")
$md.Add("")
if (-not $execution.performed) {
  $md.Add("Synthetic execution was not performed. Reasons: " + ((@($execution.skipped)) -join "; "))
} else {
  $md.Add("All datasets were generated under ``" + $script:SynthRoot + "``; every rename/copy/undo request was verified to target paths under that synthetic root.")
  $md.Add("")
  $dsRows = @()
  foreach ($d in @($execution.datasets)) {
  $dsRows += ,@([string]$d.name, [string]$d.count, [string]$d.generate_ms, [string]$d.generate_files_per_sec, [string]$d.directory)
  }
  $md.Add("### 3.1 Datasets")
  $md.Add("")
  $md.Add((New-MdTable -Headers @("Dataset", "Files", "Generate ms", "Files/s", "Directory") -Rows $dsRows))
  $md.Add("")
  $md.Add("### 3.2 Scenarios (preview / apply / undo)")
  $md.Add("")
  $scRows = @()
  foreach ($s in @($execution.scenarios)) {
    $op = [string]$s.kind
    $mode = if ($s.Contains("mode")) { [string]$s.mode } else { "-" }
    $state = if ($s.Contains("state")) { [string]$s.state } else { "-" }
    $sum = if ($s.Contains("summary")) { Format-Summary $s.summary } else { "-" }
  $scRows += ,@(
      [string]$s.name,
      $op,
      $mode,
      [string]$s.item_count,
      (Format-Ms $s.elapsed_ms),
      (Format-Ms $s.http_ms),
      (Format-Ms $s.parse_ms),
      (Fmt-Bytes ([double]$s.response_bytes)),
      $state,
      $sum,
      ([string]$s.ok + $(if ($s.timed_out) { " (timed out)" } else { "" }))
    )
  }
  $md.Add((New-MdTable -Headers @("Scenario", "Operation", "Mode", "Items", "Elapsed", "HTTP", "Parse", "Response", "State", "Summary", "OK") -Rows $scRows))
  $md.Add("")
  $md.Add("Per-item latency (elapsed / items):")
  $md.Add("")
  $latRows = @()
  foreach ($s in @($execution.scenarios)) {
    if ($s.item_count -gt 0) {
  $latRows += ,@([string]$s.name, [string]$s.item_count, (Format-Ms $s.elapsed_ms), ((Fmt-Number ([double]$s.elapsed_ms / [double]$s.item_count) 1) + " ms/item"))
    }
  }
  $md.Add((New-MdTable -Headers @("Scenario", "Items", "Elapsed", "Per item") -Rows $latRows))
  $md.Add("")
  $md.Add("### 3.3 Verification")
  $md.Add("")
  $vRows = @()
  foreach ($v in @($execution.verification)) {
  $vRows += ,@([string]$v.check, [string]$v.expected, [string]$v.actual, [string]$v.passed, $(if ($v.Contains("note")) { [string]$v.note } else { "" }))
  }
  if ($vRows.Count -gt 0) {
    $md.Add((New-MdTable -Headers @("Check", "Expected", "Actual", "Passed", "Note") -Rows $vRows))
  } else {
    $md.Add("No verification checks were recorded.")
  }
  $md.Add("")
  $md.Add("### 3.4 Hub memory")
  $md.Add("")
  $mem = $execution.memory
  $memRows = @(
    @("OS lifetime peak WorkingSet", $(if ($mem.os_peak_working_set_bytes) { Fmt-Bytes $mem.os_peak_working_set_bytes } else { "n/a" })),
    @("Sampled peak WorkingSet (200 ms)", $(if ($mem.sampled_peak_working_set_bytes) { Fmt-Bytes $mem.sampled_peak_working_set_bytes } else { "n/a" })),
    @("After read-only phases", $(if ($mem.after_read_only) { Fmt-Bytes $mem.after_read_only.working_set_bytes + " WS / " + Fmt-Bytes $mem.after_read_only.private_bytes + " private" } else { "n/a" })),
    @("After execution phases", $(if ($mem.after_execution) { Fmt-Bytes $mem.after_execution.working_set_bytes + " WS / " + Fmt-Bytes $mem.after_execution.private_bytes + " private" } else { "n/a" })),
    @("Poller samples", (([string]$mem.sample_count) + " at " + ([string]$mem.poll_interval_ms) + " ms"))
  )
  $md.Add((New-MdTable -Headers @("Metric", "Value") -Rows $memRows))
  $md.Add("")
  if (@($execution.skipped).Count -gt 0) {
    $md.Add("Skipped execution work:")
    $md.Add("")
    foreach ($sk in @($execution.skipped)) { $md.Add("- " + [string]$sk) }
    $md.Add("")
  }
}

$md.Add("## 4. Large-list paged preview, CLI preview, cancel summary and path stress (round 3)")
$md.Add("")
if (@($scalePreviews).Count -eq 0) {
  $md.Add("No large-list preview scale phases were executed.")
} else {
  $md.Add("Preview-only runs on synthetic directories. Round 3 uses the paged preview protocol: each batch of paths (``-ScaleBatchSize``, default 100000, kept under the Hub's 100000-path cap and 8 MiB body limit) is planned through ``POST /api/v1/preview?offset=<n>&limit=<n>``. The first request asks for ``limit=<ScaleFirstBatchSize>`` rows (first batch); later requests fetch ``<ScalePreviewPageSize>``-row pages. Responses are read raw (no full PowerShell JSON parse). ``First batch`` is the wall time of the first request; ``Total`` sums all requests for the dataset.")
  $md.Add("")
  $spRows = @()
  foreach ($p in @($scalePreviews)) {
    $spRows += ,@(
      [string]$p.item_count,
      [string]$p.layout,
      (Format-Ms $p.generate_ms),
      (Fmt-Bytes ([double]$p.disk_used_bytes)),
      (Format-Ms $p.first_batch_wall_ms),
      (Fmt-Bytes ([double]$p.first_batch_response_bytes)),
      (Format-Ms $p.total_wall_ms),
      [string]$p.request_count,
      (Fmt-Bytes ([double]$p.response_bytes_total)),
      (Fmt-Bytes ([double]$p.max_response_bytes)),
      (Format-Summary $p.summary),
      $(if ($p.Contains("hub_ws_sampled_peak_bytes") -and $p.hub_ws_sampled_peak_bytes) { Fmt-Bytes $p.hub_ws_sampled_peak_bytes } else { "n/a" }),
      [string]$p.ok
    )
  }
  $md.Add((New-MdTable -Headers @("Paths", "Layout", "Generate", "Disk used", "First batch", "First batch resp", "Total wall", "Requests", "Resp total", "Max resp", "Summary", "Hub WS peak (sampled)", "OK") -Rows $spRows))
  $md.Add("")
  foreach ($p in @($scalePreviews)) {
    if ($p.Contains("payload_limit_probe") -and $p.payload_limit_probe) {
      $pr = $p.payload_limit_probe
      $md.Add("- 8 MiB payload probe for " + [string]$p.item_count + " paths: single request body " + (Fmt-Bytes ([double]$pr.request_bytes)) + " -> ok=" + [string]$pr.ok + ", HTTP " + [string]$pr.http_status + " (" + [string]$pr.error + "). Batching/paging is required above the 8 MiB / 100000-path limits.")
    }
  }
  $md.Add("")
}
if (@($scaleScans).Count -gt 0) {
  $scRows = @()
  foreach ($s in @($scaleScans)) {
    $scRows += ,@(
      [string]$s.target,
      [string]$s.entry_count,
      [string]$s.files,
      [string]$s.directories,
      [string]$s.has_more,
      (Format-Ms $s.elapsed_ms),
      (Fmt-Bytes ([double]$s.response_bytes)),
      $(if ($s.Contains("hub_ws_sampled_peak_bytes") -and $s.hub_ws_sampled_peak_bytes) { Fmt-Bytes $s.hub_ws_sampled_peak_bytes } else { "n/a" }),
      [string]$s.ok
    )
  }
  $md.Add("Hub recursive scan over the synthetic datasets (``GET /api/v1/fs/scan``, bounded by ``-ScaleScanLimit``):")
  $md.Add("")
  $md.Add((New-MdTable -Headers @("Target", "Entries", "Files", "Dirs", "has_more", "Elapsed", "Response", "Hub WS peak (sampled)", "OK") -Rows $scRows))
  $md.Add("")
}
if (@($cliPreviews).Count -gt 0) {
  $clRows = @()
  foreach ($c in @($cliPreviews)) {
    $clRows += ,@(
      [string]$c.item_count,
      [string]$c.layout,
      (Format-Ms $c.generate_ms),
      (Format-Ms $c.wall_ms),
      (Fmt-Bytes ([double]$c.peak_working_set_bytes)),
      (Fmt-Bytes ([double]$c.stdout_bytes)),
      (Format-Summary $c.summary),
      [string]$c.items_omitted,
      [string]$c.ok
    )
  }
  $md.Add("CLI preview (in-process ``rh-hub.exe --cli preview --paths-file ... --summary``; bypasses the HTTP 8 MiB body limit but still caps one invocation at 100000 paths):")
  $md.Add("")
  $md.Add((New-MdTable -Headers @("Paths", "Layout", "Generate", "Wall", "Peak WS", "Stdout", "Summary", "items_omitted", "OK") -Rows $clRows))
  $md.Add("")
}
if (@($cancelTests).Count -eq 0) {
  $md.Add("No async cancel test was executed.")
} else {
  $md.Add("Async cancel test: submit ``POST /api/v1/jobs?summary=1`` with ``async:true``, wait the configured delay, then ``POST /api/v1/jobs/{id}/cancel``. Control endpoints return the compact job view by default (metadata, progress and counts; ``items: []`` with ``items_omitted: true``), so the cancel response no longer embeds every item. ``Legacy full job`` (when ``-CancelFullCompare``) is ``GET /jobs/{id}?summary=0`` measured right after, i.e. the payload the cancel response used to carry.")
  $md.Add("")
  $ctRows = @()
  foreach ($c in @($cancelTests)) {
    if (-not $c.Contains("cancel_wall_ms")) {
      $ctRows += ,@([string]$c.item_count, "n/a", "n/a", "n/a", "n/a", "n/a", "n/a", [string]$c.error, "False", "False")
      continue
    }
    $legacy = if ($c.full_response_compare) { (Format-Ms $c.full_response_compare.wall_ms) + " / " + (Fmt-Bytes ([double]$c.full_response_compare.response_bytes)) } else { "n/a" }
    $ctRows += ,@(
      [string]$c.item_count,
      [string]$c.layout,
      (Format-Ms $c.submit_wall_ms) + " / " + (Fmt-Bytes ([double]$c.submit_response_bytes)),
      (Format-Ms $c.cancel_wall_ms),
      (Fmt-Bytes ([double]$c.cancel_response_bytes)),
      [string]$c.cancel_items_omitted,
      [string]$c.cancel_state + " -> " + [string]$c.final_state,
      (Format-Summary $c.summary),
      $legacy,
      ([string]$c.cancel_within_2s) + " / " + ([string]$c.cancel_response_under_1mb),
      ([string]$c.passed)
    )
  }
  $md.Add((New-MdTable -Headers @("Items", "Layout", "Submit (wall / resp)", "Cancel response", "Cancel resp size", "items_omitted", "State", "Summary", "Legacy full job (wall / size)", "<= 2 s / < 1 MB", "Passed") -Rows $ctRows))
  $md.Add("")
}
if (@($pathStress).Count -gt 0) {
  $md.Add("Synthetic path-list stress (non-existent paths, no files created; isolates request parse, per-item failed identity checks and plan memory). 1M paths cannot be sent in one request: ``ParseRequest`` caps one request at 100000 paths and the HTTP body limit is 8 MiB, so 1M is measured as 10 batches of 100k.")
  $md.Add("")
  $psRows = @()
  foreach ($p in @($pathStress)) {
    $psRows += ,@(
      [string]$p.item_count,
      [string]$p.kind,
      [string]$p.batches,
      (Format-Ms $p.first_batch_wall_ms),
      (Format-Ms $p.total_wall_ms),
      [string]$p.request_count,
      (Fmt-Bytes ([double]$p.response_bytes_total)),
      $(if ($p.Contains("peak_working_set_bytes")) { Fmt-Bytes ([double]$p.peak_working_set_bytes) } elseif ($p.Contains("hub_ws_sampled_peak_bytes") -and $p.hub_ws_sampled_peak_bytes) { Fmt-Bytes ([double]$p.hub_ws_sampled_peak_bytes) } else { "n/a" }),
      (Format-Summary $p.summary),
      [string]$p.ok
    )
  }
  $md.Add((New-MdTable -Headers @("Paths", "Mode", "Batches", "First batch", "Total wall", "Requests", "Resp total", "Peak WS", "Summary", "OK") -Rows $psRows))
  $md.Add("")
}

$md.Add("## 5. Limitations and not-measured items")
$md.Add("")
$md.Add("- A full unbounded recursive scan of the benchmark root was **not** completed; the bounded probe and the sample subtrees are the measured scope. A full scan of a multi-hundred-GB mechanical volume is unbounded in time and can disturb production I/O.")
$md.Add("- Sample subtrees are a controlled sample selected automatically (first subdirectory plus the subdirectory with the most direct children for up to three business top-level directories); they are not a statistically random sample.")
$md.Add("- ``logical_mb_per_sec`` is derived from logical file sizes read from directory metadata. File contents are never read, so it is not disk read throughput.")
$md.Add("- Native enumeration counts accessible hidden/system entries; Hub ``fs/list`` and ``fs/scan`` filter hidden/system entries and skip reparse points, so Hub counts can be lower.")
$md.Add("- Timings are single-run measurements on a shared workstation with antivirus/security software and other concurrent agent activity; they are not isolated benchmark numbers. Per-item execution and preview latency is highly sensitive to host security scanning and background load; compare before/after numbers taken in the same session and report the load.")
$md.Add("- The synthetic execution dataset contains only small ASCII-named files in one flat directory. It does not cover large files, long paths, Unicode names, read-only/locked files, deep trees or cross-volume moves.")
$md.Add("- The cancel test covers the Hub HTTP/worker path (cancel response time and final cancelled state), not UI rendering feedback (PERF-003 UI side). UI progress within 2 s (PERF-002) is not covered here.")
$md.Add("- 1M-entry memory behaviour was not measured; 100k preview is the largest tested here. A single 1M-path HTTP preview would also exceed the Hub's 8 MiB request payload limit, and generating 1M files takes too long on the shared C: system volume. A real 500GB+ execution/undo run requires an isolated test volume.")
$md.Add("- Round 3 paged preview plans each window/batch independently: duplicate targets that span pages or batches are not merged into ``duplicate_target`` conflicts in preview (numbering/random/UUID/name-list indexes stay global within one request via ``start_index``). Execution re-plans the full batch and blocks conflicts. A single request is capped at 100000 paths and 8 MiB, so 1M entries require client-side batching; 1M real files were not generated in this run (see the round-3 report for generation/deletion timings and the reason).")
$md.Add("- Full 100k apply/undo was not run in the standard pass; execution/undo is measured at 10k (and preview/cancel at 100k). 100k execution/undo numbers would be dominated by per-item filesystem metadata/AV filtering and are not extrapolated.")
$md.Add("- The dedicated Hub binary used by this run may be built from a different commit than the repository HEAD (see environment table: Hub health git_commit vs Git HEAD).")
$md.Add("- Directory relative paths below the benchmark root are recorded for reproducibility; file names are not. Review/sanitize directory names before uploading this report to an external platform.")
$md.Add("")
$md.Add("## 6. Errors")
$md.Add("")
if ($errors.Count -gt 0) {
  foreach ($e in $errors) { $md.Add("- " + [string]$e) }
} else {
  $md.Add("None.")
}
$md.Add("")
$md.Add("## 7. Warnings")
$md.Add("")
if ($warnings.Count -gt 0) {
  foreach ($w in $warnings) { $md.Add("- " + [string]$w) }
} else {
  $md.Add("None.")
}
$md.Add("")
$md.Add("## 8. Reproduction")
$md.Add("")
$md.Add('```powershell')
$md.Add($commands.invocation)
$md.Add('```')
$md.Add("")
$md.Add("Equivalent to ``-BenchRoot <path>``; the script has no built-in drive letter and requires ``RENAME_BENCH_ROOT`` (or ``-BenchRoot``).")
$md.Add("")
$md.Add("Hub endpoints used (token supplied via ``X-RH-Token`` header, never written to disk):")
$md.Add("")
foreach ($c in $commands.read_only_endpoints) { $md.Add("- ``" + $c + "``") }
foreach ($c in $commands.execution_endpoints) { $md.Add("- ``" + $c + "``") }
foreach ($c in $commands.scale_and_cancel_endpoints) { $md.Add("- ``" + $c + "``") }
$md.Add("")
$md.Add("Full per-phase raw data, including memory samples and timing fields, is in [benchmark.json](benchmark.json).")
$md.Add("")

$jsonText = ($report | ConvertTo-Json -Depth 14)
$mdText = ($md -join "`n")

# Guard: never write the session token or the meta tag value into artifacts.
if ($script:HubToken) {
  if ($jsonText.Contains($script:HubToken)) { $jsonText = $jsonText.Replace($script:HubToken, "[REDACTED]"); $warnings.Add("token redacted from JSON") }
  if ($mdText.Contains($script:HubToken)) { $mdText = $mdText.Replace($script:HubToken, "[REDACTED]"); $warnings.Add("token redacted from Markdown") }
}

$jsonPath = Join-Path $script:OutDir "benchmark.json"
$mdPath = Join-Path $script:OutDir "benchmark.md"
Write-Utf8NoBom -Path $jsonPath -Text $jsonText
Write-Utf8NoBom -Path $mdPath -Text $mdText

# Validate JSON round-trip and key counts.
$validated = $false
try {
  $parsedBack = [System.IO.File]::ReadAllText($jsonPath) | ConvertFrom-Json
  if ($parsedBack.schema -eq "renamehub-bench/1") { $validated = $true }
} catch {
  $errors.Add("JSON validation failed: " + $_.Exception.Message)
  $status = "completed_with_errors"
}
if (-not $validated) { $warnings.Add("benchmark.json did not round-trip cleanly") }

# Copy to latest.* for convenience unless this is a smoke run that must not
# replace the archived baseline pointer.
if (-not $NoLatest) {
  try {
    $latestDir = Join-Path $script:RepoRoot "artifacts\bench"
    New-Item -ItemType Directory -Force -Path $latestDir | Out-Null
    Copy-Item -LiteralPath $jsonPath -Destination (Join-Path $latestDir "latest.json") -Force
    Copy-Item -LiteralPath $mdPath -Destination (Join-Path $latestDir "latest.md") -Force
  } catch {
    $warnings.Add("could not update artifacts/bench/latest.*: " + $_.Exception.Message)
  }
}

Write-Step "Benchmark complete"
Write-Host ("Status      : " + $status)
Write-Host ("JSON        : " + $jsonPath)
Write-Host ("Markdown    : " + $mdPath)
Write-Host ("Errors      : " + $errors.Count)
Write-Host ("Warnings    : " + $warnings.Count)
if ($errors.Count -gt 0) {
  foreach ($e in $errors) { Write-Host ("  ERROR: " + $e) }
}
if ($warnings.Count -gt 0) {
  foreach ($w in $warnings) { Write-Host ("  WARN : " + $w) }
}

if ($status -eq "completed") { exit 0 } else { exit 1 }
