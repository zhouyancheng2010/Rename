#requires -Version 5.1
<#
.SYNOPSIS
  Generate artifacts/release/release-manifest.json and its SHA256 for RenameHub.

.DESCRIPTION
  Local-only release manifest generator. It records:
    - version (VERSION file), git commit/time/dirty state, build id
    - local toolchain versions (Windows/MSVC/CMake/Go/Node/npm/Electron/NSIS/WiX/Docker)
    - Windows packages under artifacts/win (SHA256, size, mtime, SHA256SUMS cross-check)
    - Docker/Web bundle under artifacts/docker-synology/renamehub-docker-<version>/
      (tar, docker-compose.yml, DEPLOY-NOTES.txt, SHA256SUMS.txt). The compose and
      deploy-notes files contain generated deployment passwords: this script
      ONLY hashes/sizes/stats them and NEVER reads or copies their content.
    - component binaries/SPA/Electron/control-plane metadata
    - signing status (unsigned-test by default; PE signature table is inspected
      locally without network access; MSI signature is not inspected)
    - SBOM and THIRD_PARTY_LICENSES.md paths + SHA256 (generates the SBOM first
      if it is missing, unless -SkipSbom is given)
    - archived test/install-verification references and observations
    - M0-D11 known issues and V1.0 gap list references
    - warnings about stale artifacts / dirty workspace / unsigned state

  The candidate SHA256 is the SHA256 of release-manifest.json itself.

  This script never accesses the network, never reads .env files, never reads
  the content of docker-compose.yml / DEPLOY-NOTES.txt, never creates candidates
  or uploads anything, and never signs anything.

.PARAMETER CandidateId
  Candidate id to record (default: C-RENAME-001). This does NOT create a candidate.

.PARAMETER SkipDocker
  Skip the Docker/Web bundle section and Docker image inspection.

.PARAMETER SkipSbom
  Do not generate the SBOM if it is missing; reference existing files if present.

.PARAMETER Strict
  Fail when required packages, SBOM, licenses or known-issues files are missing.

.PARAMETER GeneratedAt
  Optional ISO-8601 timestamp override for reproducible manifest content.

.PARAMETER Version
  Override the VERSION file (normally leave empty).

.PARAMETER OutDir
  Directory for release-manifest.json / release-manifest.sha256
  (default: artifacts/release, relative to repo root).

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\release-manifest.ps1 -CandidateId C-RENAME-001

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\release-manifest.ps1 -SkipDocker -SkipSbom
#>
[CmdletBinding()]
param(
  [string]$CandidateId = "C-RENAME-001",
  [switch]$SkipDocker,
  [switch]$SkipSbom,
  [switch]$Strict,
  [string]$GeneratedAt = "",
  [string]$Version = "",
  [string]$OutDir = "artifacts/release"
)

$ErrorActionPreference = "Stop"

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

function Get-RepoRoot {
  return (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
}

function Get-RelativePath {
  param([string]$Base, [string]$Full)
  $baseFull = [IO.Path]::GetFullPath($Base).TrimEnd('\', '/')
  $fullPath = [IO.Path]::GetFullPath($Full)
  if ($fullPath.StartsWith($baseFull, [System.StringComparison]::OrdinalIgnoreCase)) {
    return $fullPath.Substring($baseFull.Length).TrimStart('\', '/').Replace('\', '/')
  }
  return $fullPath.Replace('\', '/')
}

function Get-Sha256Lower {
  param([string]$Path)
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $null }
  return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Get-FileMeta {
  param([string]$RepoRoot, [string]$Path)
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $null }
  $item = Get-Item -LiteralPath $Path
  return [ordered]@{
    path = Get-RelativePath -Base $RepoRoot -Full $item.FullName
    sha256 = Get-Sha256Lower -Path $item.FullName
    size = [int64]$item.Length
    modified_at = $item.LastWriteTime.ToString("yyyy-MM-ddTHH:mm:ssK")
  }
}

function Read-TextAuto {
  param([string]$Path)
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $null }
  try {
    $bytes = [IO.File]::ReadAllBytes($Path)
    if ($bytes.Length -ge 2 -and $bytes[0] -eq 0xFF -and $bytes[1] -eq 0xFE) {
      return [Text.Encoding]::Unicode.GetString($bytes, 2, $bytes.Length - 2)
    }
    if ($bytes.Length -ge 2 -and $bytes[0] -eq 0xFE -and $bytes[1] -eq 0xFF) {
      return [Text.Encoding]::BigEndianUnicode.GetString($bytes, 2, $bytes.Length - 2)
    }
    if ($bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB -and $bytes[2] -eq 0xBF) {
      return [Text.Encoding]::UTF8.GetString($bytes, 3, $bytes.Length - 3)
    }
    try {
      $utf8 = New-Object Text.UTF8Encoding($false, $true)
      return $utf8.GetString($bytes)
    } catch {
      return [Text.Encoding]::Default.GetString($bytes)
    }
  } catch {
    return $null
  }
}

function Write-Utf8NoBom {
  param([string]$Path, [string]$Text)
  $dir = Split-Path -Parent $Path
  if ($dir -and -not (Test-Path -LiteralPath $dir)) {
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
  }
  [IO.File]::WriteAllText($Path, $Text, (New-Object System.Text.UTF8Encoding($false)))
}

function Find-Exe {
  param([string]$Name, [string[]]$Candidates = @())
  $cmd = Get-Command $Name -ErrorAction SilentlyContinue
  if ($cmd -and $cmd.Source) { return $cmd.Source }
  foreach ($c in $Candidates) {
    if ($c -and (Test-Path -LiteralPath $c -PathType Leaf)) { return $c }
  }
  return $null
}

function Invoke-Capture {
  param([string]$Exe, [string[]]$Arguments = @(), [int]$MaxLines = 3)
  if (-not $Exe) { return $null }
  $prev = $ErrorActionPreference
  $ErrorActionPreference = "Continue"
  try {
    $out = & $Exe @Arguments 2>&1
    $text = @($out | ForEach-Object { [string]$_ } | Where-Object { $_ -and $_.Trim().Length -gt 0 })
    if ($text.Count -eq 0) { return $null }
    return (($text | Select-Object -First $MaxLines) -join " | ").Trim()
  } catch {
    return $null
  } finally {
    $ErrorActionPreference = $prev
  }
}

function Get-GitInfo {
  param([string]$RepoRoot)
  $info = [ordered]@{
    commit = $null
    commit_short = $null
    commit_time = $null
    dirty = $null
    dirty_file_count = $null
    dirty_files = @()
    available = $false
  }
  $git = Find-Exe -Name "git.exe"
  if (-not $git) { return $info }
  $prev = $ErrorActionPreference
  $ErrorActionPreference = "Continue"
  try {
    $commit = & $git -C $RepoRoot rev-parse HEAD 2>$null
    if ($LASTEXITCODE -eq 0 -and $commit) {
      $info.commit = ($commit | Select-Object -First 1).Trim()
      $info.commit_short = $info.commit.Substring(0, [Math]::Min(7, $info.commit.Length))
      $info.available = $true
    }
    $ct = & $git -C $RepoRoot log -1 --format=%cI 2>$null
    if ($LASTEXITCODE -eq 0 -and $ct) { $info.commit_time = ($ct | Select-Object -First 1).Trim() }
    $status = @(& $git -C $RepoRoot status --porcelain=v1 2>$null)
    if ($LASTEXITCODE -eq 0) {
      $lines = @($status | Where-Object { $_ -and $_.Trim().Length -gt 0 })
      $info.dirty_file_count = $lines.Count
      $info.dirty = ($lines.Count -gt 0)
      $info.dirty_files = @($lines | Select-Object -First 60 | ForEach-Object { $_.Trim() })
    }
  } catch {
  } finally {
    $ErrorActionPreference = $prev
  }
  return $info
}

# PE security directory check (local only, no network). Returns $true/$false or $null if not a PE file.
function Test-PeHasSignature {
  param([string]$Path)
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $null }
  $fs = $null
  $br = $null
  try {
    $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
    if ($fs.Length -lt 0x100) { return $null }
    $br = New-Object IO.BinaryReader($fs)
    if ($br.ReadUInt16() -ne 0x5A4D) { return $null }
    $fs.Position = 0x3C
    $peOffset = $br.ReadInt32()
    if ($peOffset -le 0 -or ($peOffset + 0x100) -gt $fs.Length) { return $null }
    $fs.Position = $peOffset
    if ($br.ReadUInt32() -ne 0x00004550) { return $null }
    $fs.Position = $peOffset + 4 + 20
    $magic = $br.ReadUInt16()
    $dataDirOffset = -1
    if ($magic -eq 0x10B) { $dataDirOffset = $peOffset + 4 + 20 + 96 }
    elseif ($magic -eq 0x20B) { $dataDirOffset = $peOffset + 4 + 20 + 112 }
    else { return $null }
    $fs.Position = $dataDirOffset + (4 * 8)
    $rva = $br.ReadUInt32()
    $size = $br.ReadUInt32()
    return ($size -gt 0)
  } catch {
    return $null
  } finally {
    if ($br) { $br.Close() }
    if ($fs) { $fs.Close() }
  }
}

function Read-SumsFile {
  param([string]$Path)
  $map = @{}
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $map }
  $text = Read-TextAuto -Path $Path
  if (-not $text) { return $map }
  foreach ($line in ($text -split "`r?`n")) {
    if ($line -match '^([0-9a-fA-F]{64})\s+\*?(.+?)\s*$') {
      $map[$Matches[2].Trim()] = $Matches[1].ToLowerInvariant()
    }
  }
  return $map
}

function Get-DockerInspectInfo {
  param([string]$Image)
  $info = [ordered]@{ image = $Image; found = $false; id = $null; repo_digests = @(); created = $null; arch = $null; os = $null; error = $null }
  $docker = Find-Exe -Name "docker.exe"
  if (-not $docker) { $info.error = "docker.exe not found"; return $info }
  $prev = $ErrorActionPreference
  $ErrorActionPreference = "Continue"
  try {
    $out = & $docker image inspect $Image --format '{{.Id}}|{{json .RepoDigests}}|{{.Created}}|{{.Architecture}}|{{.Os}}' 2>$null
    if ($LASTEXITCODE -eq 0 -and $out) {
      $line = ($out | Select-Object -First 1).Trim()
      $parts = $line -split '\|', 5
      if ($parts.Count -ge 5) {
        $info.id = $parts[0]
        try {
          $parsed = $parts[1] | ConvertFrom-Json
          foreach ($d in $parsed) { if ($null -ne $d) { $info.repo_digests += [string]$d } }
        } catch { }
        $info.created = $parts[2]
        $info.arch = $parts[3]
        $info.os = $parts[4]
        $info.found = $true
      }
    } else {
      $info.error = "image not present locally"
    }
  } catch {
    $info.error = $_.Exception.Message
  } finally {
    $ErrorActionPreference = $prev
  }
  return $info
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

$repoRoot = Get-RepoRoot
$versionPath = Join-Path $repoRoot "VERSION"
if (-not (Test-Path -LiteralPath $versionPath -PathType Leaf)) { throw ("VERSION file not found: " + $versionPath) }
if (-not $Version) { $Version = (Get-Content -LiteralPath $versionPath -Raw -Encoding UTF8).Trim() }
if (-not $Version) { throw "VERSION file is empty." }

$now = if ($GeneratedAt) { [DateTimeOffset]::Parse($GeneratedAt) } else { [DateTimeOffset]::Now }
$timestamp = $now.ToString("yyyy-MM-ddTHH:mm:ssK")
$warnings = New-Object System.Collections.Generic.List[string]

$git = Get-GitInfo -RepoRoot $repoRoot
$buildId = if ($git.commit_short) { $Version + "-" + $git.commit_short } else { $Version + "-unknown" }

$headTime = $null
if ($git.commit_time) {
  try { $headTime = [DateTimeOffset]::Parse($git.commit_time) } catch { }
}

# --- Toolchain --------------------------------------------------------------

$toolchain = [ordered]@{}

$osInfo = [ordered]@{ name = $null; version = $null; build = $null; arch = $null }
try {
  $os = Get-CimInstance Win32_OperatingSystem -ErrorAction Stop
  $osInfo.name = [string]$os.Caption
  $osInfo.version = [string]$os.Version
  $osInfo.build = [string]$os.BuildNumber
  $osInfo.arch = [string]$os.OSArchitecture
} catch {
  $osInfo.name = [Environment]::OSVersion.VersionString
  $osInfo.arch = [Environment]::Is64BitOperatingSystem
}
$toolchain.os = $osInfo

# MSVC
$msvc = [ordered]@{ toolset = $null; compiler = $null; vswhere = $null }
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if ($vswhere -and (Test-Path -LiteralPath $vswhere -PathType Leaf)) {
  $msvc.vswhere = Invoke-Capture -Exe $vswhere -Arguments @("-latest", "-products", "*", "-property", "installationVersion") -MaxLines 1
  $vsPath = Invoke-Capture -Exe $vswhere -Arguments @("-latest", "-products", "*", "-property", "installationPath") -MaxLines 1
  if ($vsPath) {
    $msvcRoot = Join-Path $vsPath "VC\Tools\MSVC"
    if (Test-Path -LiteralPath $msvcRoot -PathType Container) {
      $latestToolset = Get-ChildItem -LiteralPath $msvcRoot -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending | Select-Object -First 1
      if ($latestToolset) {
        $msvc.toolset = $latestToolset.Name
        $cl = Join-Path $latestToolset.FullName "bin\Hostx64\x64\cl.exe"
        if (Test-Path -LiteralPath $cl -PathType Leaf) {
          try {
            $fv = (Get-Item -LiteralPath $cl).VersionInfo.FileVersion
            if ($fv) { $msvc.compiler = [string]$fv }
          } catch { }
          if (-not $msvc.compiler) {
            $clOut = Invoke-Capture -Exe $cl -Arguments @() -MaxLines 4
            if ($clOut -and $clOut -match '(\d+\.\d+\.\d+\.\d+)') { $msvc.compiler = $Matches[1] }
          }
        }
      }
    }
  }
}
$toolchain.msvc = $msvc

$toolchain.cmake = Invoke-Capture -Exe (Find-Exe -Name "cmake.exe") -Arguments @("--version") -MaxLines 1
$toolchain.go = Invoke-Capture -Exe (Find-Exe -Name "go.exe") -Arguments @("version") -MaxLines 1
$toolchain.node = Invoke-Capture -Exe (Find-Exe -Name "node.exe") -Arguments @("--version") -MaxLines 1
$npmExe = Find-Exe -Name "npm.cmd" -Candidates @((Join-Path $env:ProgramFiles "nodejs\npm.cmd"))
if (-not $npmExe) { $npmExe = Find-Exe -Name "npm.ps1" }
$toolchain.npm = Invoke-Capture -Exe $npmExe -Arguments @("--version") -MaxLines 1
$toolchain.git = Invoke-Capture -Exe (Find-Exe -Name "git.exe") -Arguments @("--version") -MaxLines 1
$toolchain.powershell = $PSVersionTable.PSVersion.ToString()

# Electron / Chromium / Node embedded
$electronPkgPath = Join-Path $repoRoot "apps\desktop\node_modules\electron\package.json"
$electronExe = Join-Path $repoRoot "apps\desktop\node_modules\electron\dist\electron.exe"
$electron = [ordered]@{ version = $null; chromium = $null; embedded_node = $null; v8 = $null; icu = $null; openssl = $null }
if (Test-Path -LiteralPath $electronPkgPath -PathType Leaf) {
  try {
    $ep = Get-Content -LiteralPath $electronPkgPath -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($ep.version) { $electron.version = [string]$ep.version }
  } catch { }
}
if (Test-Path -LiteralPath $electronExe -PathType Leaf) {
  $prev = $ErrorActionPreference
  $ErrorActionPreference = "Continue"
  $old = $env:ELECTRON_RUN_AS_NODE
  try {
    $env:ELECTRON_RUN_AS_NODE = "1"
    $out = @(& $electronExe -e "console.log(JSON.stringify(process.versions))" 2>&1 | ForEach-Object { [string]$_ })
    $jsonLine = $out | Where-Object { $_ -match '^\s*\{.*\}\s*$' } | Select-Object -First 1
    if ($jsonLine) {
      $v = $jsonLine | ConvertFrom-Json
      if ($v.chrome) { $electron.chromium = [string]$v.chrome }
      if ($v.node) { $electron.embedded_node = [string]$v.node }
      if ($v.v8) { $electron.v8 = [string]$v.v8 }
      if ($v.icu) { $electron.icu = [string]$v.icu }
      if ($v.openssl) { $electron.openssl = [string]$v.openssl }
    }
  } catch { } finally {
    if ($null -eq $old) { Remove-Item Env:ELECTRON_RUN_AS_NODE -ErrorAction SilentlyContinue } else { $env:ELECTRON_RUN_AS_NODE = $old }
    $ErrorActionPreference = $prev
  }
}
if (-not $electron.version -or -not $electron.chromium) {
  $warnings.Add("Electron/Chromium versions were not fully detected locally (electron package/EXE missing or not executable).")
}
$toolchain.electron = $electron

# NSIS
$nsisExe = Find-Exe -Name "makensis.exe" -Candidates @("C:\Program Files (x86)\NSIS\makensis.exe", "C:\Program Files\NSIS\makensis.exe")
$nsisVer = $null
if ($nsisExe) {
  $nsisVer = Invoke-Capture -Exe $nsisExe -Arguments @("/VERSION") -MaxLines 1
  if ($nsisVer) { $nsisVer = ($nsisVer -replace '^v', '').Trim() }
}
$toolchain.nsis = $nsisVer

# WiX
$wixExe = Find-Exe -Name "wix.exe" -Candidates @((Join-Path $env:USERPROFILE ".dotnet\tools\wix.exe"))
$wixVer = $null
if ($wixExe) {
  $wixVer = Invoke-Capture -Exe $wixExe -Arguments @("--version") -MaxLines 1
}
$toolchain.wix = $wixVer

# Docker + images
$docker = [ordered]@{ version = $null; control_plane = $null; postgres = $null; golang = $null; debian = $null }
$dockerExe = Find-Exe -Name "docker.exe"
$docker.version = Invoke-Capture -Exe $dockerExe -Arguments @("--version") -MaxLines 1
if (-not $SkipDocker) {
  $docker.control_plane = Get-DockerInspectInfo -Image ("renamehub-control-plane:" + $Version)
  $docker.postgres = Get-DockerInspectInfo -Image "renamehub-postgres:16-alpine"
  $docker.golang = Get-DockerInspectInfo -Image "docker.m.daocloud.io/library/golang:1.27.5-bookworm"
  $docker.debian = Get-DockerInspectInfo -Image "debian:bookworm-slim"
  if (-not $docker.control_plane.found) { $warnings.Add("Docker image renamehub-control-plane:" + $Version + " not found locally.") }
  if (-not $docker.postgres.found) { $warnings.Add("Docker image renamehub-postgres:16-alpine not found locally.") }
} else {
  $warnings.Add("Docker image inspection skipped (-SkipDocker).")
}
$toolchain.docker = $docker

# rcedit (build tool)
$rceditPkg = Join-Path $repoRoot "build\tools\rcedit\package.json"
if (Test-Path -LiteralPath $rceditPkg -PathType Leaf) {
  try {
    $rp = Get-Content -LiteralPath $rceditPkg -Raw -Encoding UTF8 | ConvertFrom-Json
    $toolchain.rcedit = [string]$rp.version
  } catch { }
}

$toolchain.postgres_image = "docker.m.daocloud.io/library/postgres:16-alpine"
$toolchain.golang_image = "docker.m.daocloud.io/library/golang:1.27.5-bookworm"
$toolchain.debian_image = "debian:bookworm-slim"
$toolchain.go_module = "renamehub.local/control-plane"

# --- Windows packages -------------------------------------------------------

$winDir = Join-Path $repoRoot "artifacts\win"
$winSumsPath = Join-Path $winDir "SHA256SUMS.txt"
$winSums = Read-SumsFile -Path $winSumsPath
$winSumsMeta = Get-FileMeta -RepoRoot $repoRoot -Path $winSumsPath

$winDefs = @(
  @{ form = "nsis"; artifact = ("RenameHub-" + $Version + "-setup.exe"); role = "NSIS installer (per-machine)" },
  @{ form = "portable-single"; artifact = ("RenameHub-" + $Version + "-portable.exe"); role = "single-file portable" },
  @{ form = "msi"; artifact = ("RenameHub-" + $Version + ".msi"); role = "MSI installer (per-machine)" },
  @{ form = "portable-zip"; artifact = ("RenameHub-" + $Version + "-win-x64-portable.zip"); role = "ZIP portable" }
)

$packages = New-Object System.Collections.Generic.List[object]
$peChecks = New-Object System.Collections.Generic.List[object]
$winBuiltTimes = New-Object System.Collections.Generic.List[datetimeoffset]
$allWinPresent = $true

foreach ($d in $winDefs) {
  $full = Join-Path $winDir $d.artifact
  $meta = Get-FileMeta -RepoRoot $repoRoot -Path $full
  $pkg = [ordered]@{
    form = $d.form
    artifact = $d.artifact
    role = $d.role
    path = ("artifacts/win/" + $d.artifact)
    exists = $false
    sha256 = $null
    size = $null
    size_human = $null
    built_at = $null
    sha256sums_expected = $null
    sha256sums_match = $null
    pe_has_signature = $null
  }
  if ($meta) {
    $pkg.exists = $true
    $pkg.sha256 = $meta.sha256
    $pkg.size = $meta.size
    $pkg.size_human = ([string]([math]::Round($meta.size / 1MB, 2)) + " MB")
    $pkg.built_at = $meta.modified_at
    try { $winBuiltTimes.Add([DateTimeOffset]::Parse($meta.modified_at)) } catch { }
    if ($winSums.ContainsKey($d.artifact)) {
      $pkg.sha256sums_expected = $winSums[$d.artifact]
      $pkg.sha256sums_match = ($winSums[$d.artifact] -eq $meta.sha256)
      if (-not $pkg.sha256sums_match) { $warnings.Add("SHA256SUMS mismatch for artifacts/win/" + $d.artifact) }
    }
    if ($d.artifact -match '\.(exe|dll)$') {
      $sig = Test-PeHasSignature -Path $full
      $pkg.pe_has_signature = $sig
      $peChecks.Add([ordered]@{ artifact = $d.artifact; pe_has_signature = $sig; method = "PE security directory (local header check)" })
    } else {
      $pkg.pe_has_signature = "not-checked"
      $method = if ($d.artifact -match '\.msi$') { "MSI container; verify with signtool/Authenticode after signing" } else { "archive (zip); verify contained binaries with signtool/Authenticode after signing" }
      $peChecks.Add([ordered]@{ artifact = $d.artifact; pe_has_signature = "not-checked"; method = $method })
    }
  } else {
    $allWinPresent = $false
    $warnings.Add("Missing Windows package: artifacts/win/" + $d.artifact)
    if ($Strict) { throw ("Missing required Windows package: artifacts/win/" + $d.artifact) }
  }
  $packages.Add($pkg)
}

# --- Docker bundle (hash only for compose/notes; content is never read) -----

$dockerDir = Join-Path $repoRoot ("artifacts\docker-synology\renamehub-docker-" + $Version)
$dockerBundle = [ordered]@{ skipped = $false; bundle_dir = ("artifacts/docker-synology/renamehub-docker-" + $Version); files = @(); sums_match = $null; note = "" }
if ($SkipDocker) {
  $dockerBundle.skipped = $true
  $dockerBundle.note = "Skipped by -SkipDocker; Docker/Web package was not hashed or validated."
  $warnings.Add("Docker bundle skipped (-SkipDocker); packages[] does not include docker-web.")
} else {
  $tarName = "renamehub-images-" + $Version + ".tar"
  $dockerSumsPath = Join-Path $dockerDir "SHA256SUMS.txt"
  $dockerSums = Read-SumsFile -Path $dockerSumsPath
  $dockerSumsMeta = Get-FileMeta -RepoRoot $repoRoot -Path $dockerSumsPath
  $bundleDefs = @(
    @{ file = $tarName; role = "images tar"; contains_secrets = $false; upload = "deliver via project channel; not platform evidence" },
    @{ file = "docker-compose.yml"; role = "Synology compose"; contains_secrets = $true; upload = "EXCLUDE from platform evidence; deliver redacted/no-secret template only" },
    @{ file = "DEPLOY-NOTES.txt"; role = "deployment notes"; contains_secrets = $true; upload = "EXCLUDE from platform evidence; deliver redacted/no-secret version only" }
  )
  $bundleFiles = New-Object System.Collections.Generic.List[object]
  $allDockerPresent = $true
  $allDockerMatch = $true
  $tarMeta = $null
  foreach ($bd in $bundleDefs) {
    $full = Join-Path $dockerDir $bd.file
    $meta = Get-FileMeta -RepoRoot $repoRoot -Path $full
    $entry = [ordered]@{
      artifact = $bd.file
      role = $bd.role
      path = ("artifacts/docker-synology/renamehub-docker-" + $Version + "/" + $bd.file)
      exists = $false
      sha256 = $null
      size = $null
      size_human = $null
      modified_at = $null
      contains_deployment_secrets = $bd.contains_secrets
      upload_policy = $bd.upload
      sha256sums_expected = $null
      sha256sums_match = $null
    }
    if ($meta) {
      $entry.exists = $true
      $entry.sha256 = $meta.sha256
      $entry.size = $meta.size
      $entry.size_human = ([string]([math]::Round($meta.size / 1MB, 2)) + " MB")
      $entry.modified_at = $meta.modified_at
      if ($dockerSums.ContainsKey($bd.file)) {
        $entry.sha256sums_expected = $dockerSums[$bd.file]
        $entry.sha256sums_match = ($dockerSums[$bd.file] -eq $meta.sha256)
        if (-not $entry.sha256sums_match) { $allDockerMatch = $false; $warnings.Add("SHA256SUMS mismatch for docker bundle file: " + $bd.file) }
      } else {
        $allDockerMatch = $false
      }
      if ($bd.file -eq $tarName) { $tarMeta = $meta }
    } else {
      $allDockerPresent = $false
      $warnings.Add("Missing Docker bundle file: artifacts/docker-synology/renamehub-docker-" + $Version + "/" + $bd.file)
      if ($Strict) { throw ("Missing required Docker bundle file: " + $bd.file) }
    }
    $bundleFiles.Add($entry)
  }
  $dockerBundle.files = @($bundleFiles.ToArray())
  $dockerBundle.sums_file = "artifacts/docker-synology/renamehub-docker-" + $Version + "/SHA256SUMS.txt"
  $dockerBundle.sums_sha256 = $(if ($dockerSumsMeta) { $dockerSumsMeta.sha256 } else { $null })
  $dockerBundle.sums_match = $(if ($allDockerPresent -and $allDockerMatch) { $true } elseif (-not $allDockerPresent) { $false } else { $false })
  $dockerBundle.note = "docker-compose.yml 与 DEPLOY-NOTES.txt 含随机生成的数据库/管理员口令：本脚本仅记录其 SHA256/大小/时间，未读取、未复制内容；二者仅本地留存，不随候选上传，建议脱敏后交付。"
  $dockerBundle.images = [ordered]@{
    control_plane = [ordered]@{ image = ("renamehub-control-plane:" + $Version); image_id = $docker.control_plane.id; repo_digests = $docker.control_plane.repo_digests; found = $docker.control_plane.found }
    postgres = [ordered]@{ image = "renamehub-postgres:16-alpine"; image_id = $docker.postgres.id; repo_digests = $docker.postgres.repo_digests; found = $docker.postgres.found }
  }
  if ($tarMeta) {
    $packages.Add([ordered]@{
      form = "docker-web"
      artifact = $tarName
      role = "Docker/Web bundle (control-plane + postgres images; compose + notes are supporting files, see docker_bundle)"
      path = ("artifacts/docker-synology/renamehub-docker-" + $Version + "/" + $tarName)
      exists = $true
      sha256 = $tarMeta.sha256
      size = $tarMeta.size
      size_human = ([string]([math]::Round($tarMeta.size / 1MB, 2)) + " MB")
      built_at = $tarMeta.modified_at
      sha256sums_expected = $(if ($dockerSums.ContainsKey($tarName)) { $dockerSums[$tarName] } else { $null })
      sha256sums_match = $(if ($dockerSums.ContainsKey($tarName)) { ($dockerSums[$tarName] -eq $tarMeta.sha256) } else { $null })
      pe_has_signature = "not-applicable"
    })
  } else {
    $packages.Add([ordered]@{
      form = "docker-web"
      artifact = $tarName
      role = "Docker/Web bundle"
      path = ("artifacts/docker-synology/renamehub-docker-" + $Version + "/" + $tarName)
      exists = $false
      sha256 = $null
      size = $null
      size_human = $null
      built_at = $null
      sha256sums_expected = $null
      sha256sums_match = $null
      pe_has_signature = "not-applicable"
    })
  }
}

# --- Components -------------------------------------------------------------

$components = [ordered]@{}

$hubPath = Join-Path $repoRoot "build\bin\Release\rh-hub.exe"
$servicePath = Join-Path $repoRoot "build\bin\Release\rh-service.exe"
$shellExtPath = Join-Path $repoRoot "build\bin\Release\RenameHubShellExt.dll"
$spaRoot = Join-Path $repoRoot "apps\web\dist"
$cpWin = Join-Path $repoRoot "build\bin\control-plane\rh-server.exe"
$cpLinux = Join-Path $repoRoot "build\bin\control-plane\rh-server-linux-amd64"

$cmakeCommit = $null
$cachePath = Join-Path $repoRoot "build\CMakeCache.txt"
if (Test-Path -LiteralPath $cachePath -PathType Leaf) {
  $line = Select-String -LiteralPath $cachePath -Pattern '^RH_GIT_COMMIT:STRING=(.+)$' -ErrorAction SilentlyContinue | Select-Object -First 1
  if ($line) { $cmakeCommit = $line.Matches[0].Groups[1].Value.Trim() }
}

function Get-ComponentInfo {
  param([string]$RepoRoot, [string]$Path, [string]$Version, [string]$Extra = "")
  $meta = Get-FileMeta -RepoRoot $RepoRoot -Path $Path
  $c = [ordered]@{ path = (Get-RelativePath -Base $RepoRoot -Full $Path); exists = $false; sha256 = $null; size = $null; built_at = $null; version = $Version }
  if ($meta) {
    $c.exists = $true
    $c.sha256 = $meta.sha256
    $c.size = $meta.size
    $c.built_at = $meta.modified_at
  }
  return $c
}

$components.hub = Get-ComponentInfo -RepoRoot $repoRoot -Path $hubPath -Version $Version
$components.hub.cmake_git_commit = $cmakeCommit
$components.service = Get-ComponentInfo -RepoRoot $repoRoot -Path $servicePath -Version $Version
$components.shell_ext = Get-ComponentInfo -RepoRoot $repoRoot -Path $shellExtPath -Version $Version

# SPA tree hash
$spaIndex = Join-Path $spaRoot "index.html"
$spaIndexMeta = Get-FileMeta -RepoRoot $repoRoot -Path $spaIndex
$spaTreeHash = $null
$spaFileCount = $null
if (Test-Path -LiteralPath $spaRoot -PathType Container) {
  $files = Get-ChildItem -LiteralPath $spaRoot -Recurse -File -ErrorAction SilentlyContinue | Sort-Object FullName
  $lines = New-Object System.Collections.Generic.List[string]
  foreach ($f in $files) {
    $rel = Get-RelativePath -Base $spaRoot -Full $f.FullName
    $h = Get-Sha256Lower -Path $f.FullName
    $lines.Add(($h + "  " + $rel))
  }
  $text = ($lines -join "`n") + "`n"
  $sha = [System.Security.Cryptography.SHA256]::Create()
  try {
    $hashBytes = $sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($text))
    $spaTreeHash = (([BitConverter]::ToString($hashBytes)) -replace "-", "").ToLowerInvariant()
    $spaFileCount = $files.Count
  } finally { $sha.Dispose() }
}
$components.spa = [ordered]@{
  path = "apps/web/dist"
  exists = $(if ($spaIndexMeta) { $true } else { $false })
  index_sha256 = $(if ($spaIndexMeta) { $spaIndexMeta.sha256 } else { $null })
  tree_sha256 = $spaTreeHash
  tree_file_count = $spaFileCount
  built_at = $(if ($spaIndexMeta) { $spaIndexMeta.modified_at } else { $null })
  version = $Version
}

$electronLicense = Join-Path $repoRoot "apps\desktop\node_modules\electron\dist\LICENSE"
$chromiumNotices = Join-Path $repoRoot "apps\desktop\node_modules\electron\dist\LICENSES.chromium.html"
$components.electron = [ordered]@{
  version = $electron.version
  chromium_version = $electron.chromium
  embedded_node_version = $electron.embedded_node
  path = "apps/desktop/node_modules/electron/dist"
  electron_exe_sha256 = (Get-Sha256Lower -Path $electronExe)
  electron_exe_size = $(if (Test-Path -LiteralPath $electronExe -PathType Leaf) { (Get-Item -LiteralPath $electronExe).Length } else { $null })
  license_sha256 = (Get-Sha256Lower -Path $electronLicense)
  chromium_notices_sha256 = (Get-Sha256Lower -Path $chromiumNotices)
  chromium_notices_size = $(if (Test-Path -LiteralPath $chromiumNotices -PathType Leaf) { (Get-Item -LiteralPath $chromiumNotices).Length } else { $null })
}

$cpWinInfo = Get-ComponentInfo -RepoRoot $repoRoot -Path $cpWin -Version $Version
$cpLinuxInfo = Get-ComponentInfo -RepoRoot $repoRoot -Path $cpLinux -Version $Version
$cpImageInfo = $null
if (-not $SkipDocker) {
  $cpImageInfo = [ordered]@{
    image = ("renamehub-control-plane:" + $Version)
    image_id = $docker.control_plane.id
    repo_digests = $docker.control_plane.repo_digests
    found = $docker.control_plane.found
    build_id_in_image = "not-embedded-as-label; verify /api/v1/health in container"
  }
}
$components.control_plane = [ordered]@{
  version = $Version
  build_id = $buildId
  go_module = "renamehub.local/control-plane"
  windows_binary = $cpWinInfo
  linux_binary = $cpLinuxInfo
  docker_image = $cpImageInfo
}

$components.installers = [ordered]@{
  forms = @("nsis", "portable-single", "msi", "portable-zip", "docker-web")
  windows_sha256sums = [ordered]@{
    path = "artifacts/win/SHA256SUMS.txt"
    exists = $(if ($winSumsMeta) { $true } else { $false })
    sha256 = $(if ($winSumsMeta) { $winSumsMeta.sha256 } else { $null })
    entries = $winSums.Count
  }
  wixpdb_excluded = $true
  note = "artifacts/win/RenameHub-<version>.wixpdb is a debug symbol file and is excluded from delivery and evidence."
}

# --- Signing ----------------------------------------------------------------

$peSignedCount = 0
$peCheckedCount = 0
foreach ($c in $peChecks) {
  if ($c.pe_has_signature -eq $true) { $peSignedCount++ }
  if ($c.pe_has_signature -eq $true -or $c.pe_has_signature -eq $false) { $peCheckedCount++ }
}
$signingStatus = if ($peSignedCount -gt 0) { "signed-unverified" } else { "unsigned-test" }
if ($signingStatus -eq "unsigned-test") {
  $warnings.Add("Packages are unsigned (signing.status=unsigned-test); not valid for formal release.")
} else {
  $warnings.Add("PE signatures detected on some packages (signing.status=signed-unverified); verify chain/timestamp with signtool/Authenticode before release.")
}
$signing = [ordered]@{
  status = $signingStatus
  certificate = $null
  timestamp = $null
  authenticode_verified = $false
  pe_checked = $peCheckedCount
  pe_signed = $peSignedCount
  checks = @($peChecks.ToArray())
  note = "未签名测试包（unsigned-test）：当前无代码签名证书，Windows 安装包/可执行文件未签名；不得作为正式发布包。本脚本仅检查本地 PE 安全目录（无网络、非 Authenticode 验证）；MSI 容器签名未检查。证书到位后需用 signtool 签名并复核链/时间戳。"
}

# --- SBOM / licenses --------------------------------------------------------

$releaseDir = if ([IO.Path]::IsPathRooted($OutDir)) { [IO.Path]::GetFullPath($OutDir) } else { [IO.Path]::GetFullPath((Join-Path $repoRoot $OutDir)) }

$sbom = [ordered]@{ skipped = $false; format = "CycloneDX"; spec_version = "1.5"; path = "SBOM/cyclonedx.json"; exists = $false; sha256 = $null; generated_at = $null; component_count = $null; snapshot = $null; legal_review = "required"; note = "" }
$licenses = [ordered]@{ path = "THIRD_PARTY_LICENSES.md"; exists = $false; sha256 = $null; reviewed = $false; legal_review_required = $true; snapshot = $null; unknown_or_unverified_components = $null; note = "" }

$sbomPath = Join-Path $repoRoot "SBOM\cyclonedx.json"
if ($SkipSbom) {
  $sbom.skipped = $true
  $sbom.note = "Skipped by -SkipSbom; existing SBOM files (if any) are referenced below."
  if (-not (Test-Path -LiteralPath $sbomPath -PathType Leaf)) { $warnings.Add("SBOM missing and -SkipSbom set."); if ($Strict) { throw "SBOM/cyclonedx.json is missing (-SkipSbom)." } }
} elseif (-not (Test-Path -LiteralPath $sbomPath -PathType Leaf)) {
  $sbomScript = Join-Path $PSScriptRoot "release-sbom.ps1"
  if (-not (Test-Path -LiteralPath $sbomScript -PathType Leaf)) {
    $warnings.Add("SBOM missing and scripts/release-sbom.ps1 not found.")
    if ($Strict) { throw "SBOM missing and release-sbom.ps1 not found." }
  } else {
    try {
      Write-Host "SBOM missing; generating via scripts/release-sbom.ps1 ..."
      if ($SkipDocker) { & $sbomScript -SkipDocker } else { & $sbomScript }
      if ($LASTEXITCODE -ne 0 -and $null -ne $LASTEXITCODE) { $warnings.Add("release-sbom.ps1 exited with code " + $LASTEXITCODE) }
    } catch {
      $warnings.Add("Failed to generate SBOM: " + $_.Exception.Message)
    }
  }
}

if (Test-Path -LiteralPath $sbomPath -PathType Leaf) {
  $sbomMeta = Get-FileMeta -RepoRoot $repoRoot -Path $sbomPath
  $sbom.exists = $true
  $sbom.sha256 = $sbomMeta.sha256
  try {
    $sbomJson = Get-Content -LiteralPath $sbomPath -Raw -Encoding UTF8 | ConvertFrom-Json
    $sbom.generated_at = [string]$sbomJson.metadata.timestamp
    $sbom.component_count = @($sbomJson.components).Count
    $unknownCount = 0
    foreach ($c in @($sbomJson.components)) {
      $status = $null
      foreach ($p in @($c.properties)) {
        if ($p.name -eq "renamehub:license_status") { $status = [string]$p.value }
      }
      if ($status -and $status -notin @("verified-local", "declared-metadata", "mapped-known")) { $unknownCount++ }
    }
    $licenses.unknown_or_unverified_components = $unknownCount
  } catch {
    $warnings.Add("Could not parse SBOM metadata: " + $_.Exception.Message)
  }
  $latestSnap = Get-ChildItem -LiteralPath $releaseDir -File -Filter "sbom-*.json" -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
  if ($latestSnap) {
    $sbom.snapshot = [ordered]@{ path = (Get-RelativePath -Base $repoRoot -Full $latestSnap.FullName); sha256 = (Get-Sha256Lower -Path $latestSnap.FullName); modified_at = $latestSnap.LastWriteTime.ToString("yyyy-MM-ddTHH:mm:ssK") }
  }
  $sbom.note = "CycloneDX 1.5 SBOM; draft evidence, legal review required. Covers product components, C++ headers, derived data, Go modules, Node packages, Electron/Chromium runtime, Docker images and non-code assets; does not enumerate every OS package in container images or every Chromium third-party component."
  if (-not $SkipSbom) {
    # The SBOM was generated at or before manifest time; keep its own timestamp.
    $sbom.generated_by = "scripts/release-sbom.ps1"
  }
} else {
  $warnings.Add("SBOM/cyclonedx.json is missing.")
  if ($Strict) { throw "SBOM/cyclonedx.json is missing." }
}

$licensesPath = Join-Path $repoRoot "THIRD_PARTY_LICENSES.md"
if (Test-Path -LiteralPath $licensesPath -PathType Leaf) {
  $licMeta = Get-FileMeta -RepoRoot $repoRoot -Path $licensesPath
  $licenses.exists = $true
  $licenses.sha256 = $licMeta.sha256
  $latestLic = Get-ChildItem -LiteralPath $releaseDir -File -Filter "licenses-*.md" -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
  if ($latestLic) {
    $licenses.snapshot = [ordered]@{ path = (Get-RelativePath -Base $repoRoot -Full $latestLic.FullName); sha256 = (Get-Sha256Lower -Path $latestLic.FullName); modified_at = $latestLic.LastWriteTime.ToString("yyyy-MM-ddTHH:mm:ssK") }
  }
  $licenses.note = "Draft third-party license inventory; NOT reviewed by legal. Unknown/unverified items are listed explicitly; no legal conclusion is made."
  $warnings.Add("THIRD_PARTY_LICENSES.md has not been reviewed by legal.")
} else {
  $warnings.Add("THIRD_PARTY_LICENSES.md is missing.")
  if ($Strict) { throw "THIRD_PARTY_LICENSES.md is missing." }
}

# --- Tests / install verification ------------------------------------------

$tests = [ordered]@{}
$testRunsDir = Join-Path $repoRoot "artifacts\test-runs"
$latestTestRun = $null
if (Test-Path -LiteralPath $testRunsDir -PathType Container) {
  $latestTestRun = Get-ChildItem -LiteralPath $testRunsDir -Directory -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
}
$testRunInfo = [ordered]@{ run_id = $null; path = $null; exists = $false; files = @(); ctest = $null; go = $null; ui = $null; control_plane_ui = $null }
$latestTestMtime = $null
if ($latestTestRun) {
  $testRunInfo.run_id = $latestTestRun.Name
  $testRunInfo.path = Get-RelativePath -Base $repoRoot -Full $latestTestRun.FullName
  $testRunInfo.exists = $true
  $files = @(Get-ChildItem -LiteralPath $latestTestRun.FullName -File -ErrorAction SilentlyContinue | Sort-Object Name)
  $fileList = New-Object System.Collections.Generic.List[object]
  foreach ($f in $files) {
    $m = Get-FileMeta -RepoRoot $repoRoot -Path $f.FullName
    $fileList.Add([ordered]@{ file = $f.Name; sha256 = $m.sha256; size = $m.size; modified_at = $m.modified_at })
    if (-not $latestTestMtime -or $f.LastWriteTime -gt $latestTestMtime) { $latestTestMtime = $f.LastWriteTime }
    $txt = Read-TextAuto -Path $f.FullName
    if (-not $txt) { continue }
    if ($f.Name -eq "ctest.log") {
      $ct = [ordered]@{ passed = $null; total = $null; time_sec = $null; raw_tail = @() }
      if ($txt -match '(\d+)% tests passed out of (\d+)') { $ct.passed = [int]$Matches[1]; $ct.total = [int]$Matches[2] }
      if ($txt -match 'Total Test time \(real\) =\s*([\d.]+)\s*sec') { $ct.time_sec = [double]$Matches[1] }
      $ct.raw_tail = @(($txt -split "`r?`n") | Where-Object { $_.Trim() } | Select-Object -Last 4)
      $testRunInfo.ctest = $ct
    } elseif ($f.Name -eq "go-test.log") {
      $go = [ordered]@{ ok_packages = 0; no_test_packages = 0; fail_packages = 0; lines = @() }
      foreach ($l in ($txt -split "`r?`n")) {
        if ($l -match '^ok\s+') { $go.ok_packages++ }
        elseif ($l -match '^\?\s+') { $go.no_test_packages++ }
        elseif ($l -match '^(FAIL|--- FAIL)') { $go.fail_packages++ }
      }
      $go.lines = @(($txt -split "`r?`n") | Where-Object { $_.Trim() } | Select-Object -First 12)
      $testRunInfo.go = $go
    } elseif ($f.Name -eq "ui-tests.log") {
      $ui = [ordered]@{ scripts = @(); failed = 0 }
      foreach ($m in [regex]::Matches($txt, '(?m)^=== (.+?) exit=(\d+) ===\s*$')) {
        $ui.scripts += [ordered]@{ script = $m.Groups[1].Value.Trim(); exit = [int]$m.Groups[2].Value }
        if ([int]$m.Groups[2].Value -ne 0) { $ui.failed++ }
      }
      $testRunInfo.ui = $ui
    } elseif ($f.Name -eq "control-plane-ui.log") {
      $cp = [ordered]@{ ok = $false; system_build = $null; page_errors = $null; lines = @() }
      if ($txt -match 'CONTROL_PLANE_UI_OK') { $cp.ok = $true }
      if ($txt -match 'SYSTEM_BUILD=(\S+)') { $cp.system_build = $Matches[1] }
      if ($txt -match 'PAGE_ERRORS=(\d+)') { $cp.page_errors = [int]$Matches[1] }
      $cp.lines = @(($txt -split "`r?`n") | Where-Object { $_.Trim() } | Select-Object -First 12)
      $testRunInfo.control_plane_ui = $cp
    }
  }
  $testRunInfo.files = @($fileList.ToArray())
} else {
  $warnings.Add("No archived test run found under artifacts/test-runs/.")
}
$tests.test_runs = $testRunInfo

$installDir = Join-Path $repoRoot "artifacts\release\install-verification"
$installInfo = [ordered]@{ path = "artifacts/release/install-verification"; exists = $false; files = @(); observations = @(); runs = @(); msi_uninstall_log_found = $false; latest_action_log_at = $null; note = "Action logs (msi-install*/nsis-install*/nsis-uninstall*) are parsed for exit codes; run directories with summary.md/result.json (e.g. Collect mode) are summarized under runs." }
$latestInstallMtime = $null
$latestInstallActionMtime = $null
if (Test-Path -LiteralPath $installDir -PathType Container) {
  $installInfo.exists = $true
  $instFiles = @(Get-ChildItem -LiteralPath $installDir -Recurse -File -ErrorAction SilentlyContinue | Sort-Object FullName)
  $instList = New-Object System.Collections.Generic.List[object]
  $obs = New-Object System.Collections.Generic.List[object]
  foreach ($f in $instFiles) {
    $m = Get-FileMeta -RepoRoot $repoRoot -Path $f.FullName
    $instList.Add([ordered]@{ file = (Get-RelativePath -Base $installDir -Full $f.FullName); sha256 = $m.sha256; size = $m.size; modified_at = $m.modified_at })
    if (-not $latestInstallMtime -or $f.LastWriteTime -gt $latestInstallMtime) { $latestInstallMtime = $f.LastWriteTime }
    $name = $f.Name
    if (($name -like "msi-install*.log" -or $name -like "install-msi*.log" -or $name -like "reinstall-msi*.log" -or $name -like "restore-msi*.log" -or $name -like "initial-uninstall-msi*.log" -or $name -like "nsis-install*.log" -or $name -like "nsis-uninstall*.log" -or $name -like "msi-uninstall*.log")) {
      if (-not $latestInstallActionMtime -or $f.LastWriteTime -gt $latestInstallActionMtime) { $latestInstallActionMtime = $f.LastWriteTime }
    }
    $txt = Read-TextAuto -Path $f.FullName
    if (-not $txt) { continue }
    $rel = Get-RelativePath -Base $installDir -Full $f.FullName
    $isLegacy = -not ($rel -match '^(final-|20261230-)')
    if ($name -like "msi-install*.log" -or $name -like "install-msi*.log" -or $name -like "reinstall-msi*.log" -or $name -like "restore-msi*.log") {
      $codes = @([regex]::Matches($txt, 'MainEngineThread is returning (\d+)') | ForEach-Object { [int]$_.Groups[1].Value })
      $last = if ($codes.Count -gt 0) { $codes[$codes.Count - 1] } else { $null }
      $obsKind = "msi-install"
      $obsNote = "Observed from MSI verbose log (MainEngineThread return code)."
      if ($name -like "reinstall-msi*.log") { $obsKind = "msi-reinstall"; $obsNote = "MSI same-version maintenance install (REINSTALL=ALL REINSTALLMODE=vomus)." }
      elseif ($name -like "restore-msi*.log") { $obsKind = "msi-restore"; $obsNote = "MSI reinstall of the current package after a downgrade attempt." }
      $obs.Add([ordered]@{ kind = $obsKind; file = $rel; exit_code = $last; result = $(if ($last -eq 0) { "success" } elseif ($null -ne $last) { "failed" } else { "unknown" }); legacy = $isLegacy; modified_at = $m.modified_at; note = $obsNote })
    } elseif ($name -like "nsis-install*.log") {
      $codes = @([regex]::Matches($txt, 'install_exit=(\d+)') | ForEach-Object { [int]$_.Groups[1].Value })
      $last = if ($codes.Count -gt 0) { $codes[$codes.Count - 1] } else { $null }
      $hub = $null
      if ($txt -match 'hub=(\S+) version=(\S+) commit=(\S+)') { $hub = [ordered]@{ ok = $Matches[1]; version = $Matches[2]; commit = $Matches[3] } }
      $obs.Add([ordered]@{ kind = "nsis-install"; file = $rel; exit_code = $last; result = $(if ($last -eq 0) { "success" } elseif ($null -ne $last) { "failed" } else { "unknown" }); legacy = $isLegacy; modified_at = $m.modified_at; hub = $hub })
    } elseif ($name -like "nsis-uninstall*.log") {
      $codes = @([regex]::Matches($txt, 'uninstall_exit=(\d+)') | ForEach-Object { [int]$_.Groups[1].Value })
      $last = if ($codes.Count -gt 0) { $codes[$codes.Count - 1] } else { $null }
      $obs.Add([ordered]@{ kind = "nsis-uninstall"; file = $rel; exit_code = $last; result = $(if ($last -eq 0) { "success" } elseif ($null -ne $last) { "failed" } else { "unknown" }); legacy = $isLegacy; modified_at = $m.modified_at; note = "Uninstall transcript; see log for registry/service/process checks." })
    } elseif ($name -like "msi-uninstall*.log" -or $name -like "initial-uninstall-msi*.log") {
      $installInfo.msi_uninstall_log_found = $true
      $codes = @([regex]::Matches($txt, 'MainEngineThread is returning (\d+)') | ForEach-Object { [int]$_.Groups[1].Value })
      $last = if ($codes.Count -gt 0) { $codes[$codes.Count - 1] } else { $null }
      $obs.Add([ordered]@{ kind = "msi-uninstall"; file = $rel; exit_code = $last; result = $(if ($last -eq 0) { "success" } elseif ($null -ne $last) { "failed" } else { "unknown" }); legacy = $isLegacy; modified_at = $m.modified_at; note = "Observed from MSI verbose uninstall log (MainEngineThread return code)." })
    }
  }
  $installInfo.files = @($instList.ToArray())
  $installInfo.observations = @($obs.ToArray())
  if ($latestInstallActionMtime) { $installInfo.latest_action_log_at = $latestInstallActionMtime.ToString("yyyy-MM-ddTHH:mm:ssK") }
  $runs = New-Object System.Collections.Generic.List[object]
  foreach ($d in @(Get-ChildItem -LiteralPath $installDir -Directory -ErrorAction SilentlyContinue | Sort-Object Name)) {
    $runFiles = @(Get-ChildItem -LiteralPath $d.FullName -File -ErrorAction SilentlyContinue)
    if ($runFiles.Count -eq 0) { continue }
    $run = [ordered]@{
      run_id = $d.Name
      path = (Get-RelativePath -Base $repoRoot -Full $d.FullName)
      file_count = $runFiles.Count
      latest_modified_at = (($runFiles | Sort-Object LastWriteTime -Descending | Select-Object -First 1).LastWriteTime.ToString("yyyy-MM-ddTHH:mm:ssK"))
      overall = $null
      mode = $null
      checks = $null
      summary_file = $null
      result_file = $null
    }
    $summaryFile = Join-Path $d.FullName "summary.md"
    if (Test-Path -LiteralPath $summaryFile -PathType Leaf) {
      $run.summary_file = (Get-RelativePath -Base $repoRoot -Full $summaryFile)
      $st = Read-TextAuto -Path $summaryFile
      if ($st) {
        if ($st -match '\|\s*Overall\s*\|\s*\*\*(.+?)\*\*') { $run.overall = $Matches[1].Trim() }
        if ($st -match '\|\s*Mode\s*\|\s*(.+?)\s*\|') { $run.mode = $Matches[1].Trim() }
        if ($st -match '## Checks \((\d+) PASS / (\d+) FAIL / (\d+) WARN / (\d+) SKIP / (\d+) INFO\)') {
          $run.checks = [ordered]@{ pass = [int]$Matches[1]; fail = [int]$Matches[2]; warn = [int]$Matches[3]; skip = [int]$Matches[4]; info = [int]$Matches[5] }
        }
      }
    }
    $resultFile = Join-Path $d.FullName "result.json"
    if (Test-Path -LiteralPath $resultFile -PathType Leaf) { $run.result_file = (Get-RelativePath -Base $repoRoot -Full $resultFile) }
    $runs.Add($run)
  }
  $installInfo.runs = @($runs.ToArray())
  if (-not $installInfo.msi_uninstall_log_found) { $warnings.Add("No MSI uninstall log found under artifacts/release/install-verification/.") }
} else {
  $warnings.Add("No install-verification directory found under artifacts/release/install-verification/.")
}
$tests.install_verification = $installInfo

# --- Round-2 verification evidence (upgrade/downgrade, portable, docker, shell, LAN, signing) ---

function Get-LatestEvidenceRun {
  param([string]$RootRel)
  $dir = Join-Path $repoRoot $RootRel
  if (-not (Test-Path -LiteralPath $dir -PathType Container)) { return $null }
  return (Get-ChildItem -LiteralPath $dir -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending | Select-Object -First 1)
}

function Get-EvidenceRunSummary {
  param([object]$RunDir)
  $info = [ordered]@{ exists = $false; overall = $null; mode = $null; checks = $null; summary_file = $null; result_file = $null }
  if (-not $RunDir) { return $info }
  $sf = Join-Path $RunDir.FullName 'summary.md'
  if (Test-Path -LiteralPath $sf -PathType Leaf) {
    $info.exists = $true
    $info.summary_file = (Get-RelativePath -Base $repoRoot -Full $sf)
    $st = Read-TextAuto -Path $sf
    if ($st) {
      if ($st -match '\|\s*Overall\s*\|\s*\*\*(.+?)\*\*') { $info.overall = $Matches[1].Trim() }
      if ($st -match '\|\s*Mode\s*\|\s*(.+?)\s*\|') { $info.mode = $Matches[1].Trim() }
      if ($st -match '## Checks \((\d+) PASS / (\d+) FAIL / (\d+) WARN / (\d+) SKIP / (\d+) INFO\)') { $info.checks = [ordered]@{ pass = [int]$Matches[1]; fail = [int]$Matches[2]; warn = [int]$Matches[3]; skip = [int]$Matches[4]; info = [int]$Matches[5] } }
    }
  }
  $rf = Join-Path $RunDir.FullName 'result.json'
  if (Test-Path -LiteralPath $rf -PathType Leaf) { $info.result_file = (Get-RelativePath -Base $repoRoot -Full $rf) }
  return $info
}

# Upgrade / downgrade runs (from install-verification)
$upgradeRuns = New-Object System.Collections.Generic.List[object]
foreach ($ur in @($installInfo.runs | Where-Object { $_.mode -eq 'UpgradeDowngrade' })) {
  $runDir = Join-Path $repoRoot ($ur.path.Replace('/', '\'))
  $st = Read-TextAuto -Path (Join-Path $runDir 'summary.md')
  $targetKind = ''
  $targetPkg = ''
  $downgradeStatus = ''
  $targetSha = ''
  if ($st) {
    if ($st -match 'Target package: (.+?) \(kind=(Msi|Nsis), version=([^,]+), sha256=([0-9a-fA-F]+)') {
      $targetPkg = $Matches[1]
      $targetKind = $Matches[2]
      $targetSha = $Matches[4]
    } elseif ($st -match 'Target package:.*\(kind=(Msi|Nsis),') {
      $targetKind = $Matches[1]
    }
    if ($st -match '\| DOWNGRADE \|[^|]*\|[^|]*\| (SKIP|PASS|FAIL|WARN) \|') { $downgradeStatus = $Matches[1] }
  }
  $upgradeRuns.Add([ordered]@{
    run_id = $ur.run_id
    path = $ur.path
    overall = $ur.overall
    checks = $ur.checks
    target_package = $targetPkg
    target_kind = $targetKind
    target_sha256 = $targetSha
    downgrade_status = $downgradeStatus
    downgrade_exercised = ($downgradeStatus -in @('PASS', 'FAIL', 'WARN'))
  })
}
$tests.upgrade_downgrade = [ordered]@{
  runs = @($upgradeRuns.ToArray())
  same_version_reinstall_exercised = (@($upgradeRuns | Where-Object { $_.overall -eq 'PASS' }).Count -gt 0)
  downgrade_exercised = (@($upgradeRuns | Where-Object { $_.downgrade_exercised }).Count -gt 0)
  downgrade_status = $(if (@($upgradeRuns | Where-Object { $_.downgrade_exercised }).Count -gt 0) { 'see runs' } else { 'SKIP' })
  note = "Same-version reinstall/repair was executed on the current installation (MSI REINSTALL=ALL REINSTALLMODE=vomus and NSIS /S overwrite). Downgrade was NOT exercised: only 0.1.0 exists under artifacts/win (no older package) and no package was fabricated; the downgrade step is recorded as SKIP, not PASS. A true cross-version upgrade also requires a higher-version package."
}

# Portable / ZIP verification
$portableRun = Get-LatestEvidenceRun -RootRel 'artifacts/release/portable-verification'
$portableSummary = Get-EvidenceRunSummary -RunDir $portableRun
$portableInfo = [ordered]@{
  path = 'artifacts/release/portable-verification'
  exists = [bool]($portableRun)
  run_id = $(if ($portableRun) { $portableRun.Name } else { $null })
  overall = $portableSummary.overall
  checks = $portableSummary.checks
  summary_file = $portableSummary.summary_file
  result_file = $portableSummary.result_file
  launch_port = $null
  single = $null
  zip = $null
  cleanup = $null
  note = 'Single-file portable /EXTRACT and ZIP portable are launched on an isolated Local Hub port with an isolated Electron profile; the installed app/service/context menu/18420/18081 must stay unchanged. Extraction and profiles are cleaned up after the run.'
}
if ($portableRun) {
  $prf = Join-Path $portableRun.FullName 'result.json'
  if (Test-Path -LiteralPath $prf -PathType Leaf) {
    try {
      $pr = Get-Content -LiteralPath $prf -Raw -Encoding UTF8 | ConvertFrom-Json
      if ($pr.Data) {
        if ($pr.Data.Single) {
          $s = $pr.Data.Single
          if ($s.launch -and $s.launch.Result -and $s.launch.Result.port) { $portableInfo.launch_port = $s.launch.Result.port }
          $portableInfo.single = [ordered]@{
            package = [string]$s.package
            extract_exit = $s.extract_exit
            extract_duration_s = $s.extract_duration_s
            extract_dir = [string]$s.extract_dir
            launch_exit = $(if ($s.launch) { $s.launch.ExitCode } else { $null })
            page_loaded = $(if ($s.launch -and $s.launch.Result) { [bool]$s.launch.Result.page_loaded } else { $null })
            app_pid = $(if ($s.launch -and $s.launch.Result) { $s.launch.Result.app_pid } else { $null })
          }
        }
        if ($pr.Data.Zip) {
          $z = $pr.Data.Zip
          $portableInfo.zip = [ordered]@{
            package = [string]$z.package
            extract_dir = [string]$z.extract_dir
            extract_duration_s = $z.extract_duration_s
            launch_exit = $(if ($z.launch) { $z.launch.ExitCode } else { $null })
            page_loaded = $(if ($z.launch -and $z.launch.Result) { [bool]$z.launch.Result.page_loaded } else { $null })
            app_pid = $(if ($z.launch -and $z.launch.Result) { $z.launch.Result.app_pid } else { $null })
          }
        }
        if ($pr.Data.Cleanup) {
          $portableInfo.cleanup = [ordered]@{
            single_removed = [bool]$pr.Data.Cleanup.single_removed
            zip_removed = [bool]$pr.Data.Cleanup.zip_removed
            profiles_removed = [bool]$pr.Data.Cleanup.profiles_removed
          }
        }
      }
    } catch { }
  }
}
$tests.portable_verification = $portableInfo

# Docker Compose verification
$dockerRun = Get-LatestEvidenceRun -RootRel 'artifacts/release/docker-verification'
$dockerSummary = Get-EvidenceRunSummary -RunDir $dockerRun
$dockerVerifyInfo = [ordered]@{
  path = 'artifacts/release/docker-verification'
  exists = [bool]($dockerRun)
  run_id = $(if ($dockerRun) { $dockerRun.Name } else { $null })
  overall = $dockerSummary.overall
  checks = $dockerSummary.checks
  summary_file = $dockerSummary.summary_file
  result_file = $dockerSummary.result_file
  image_tag = $null
  image_id = $null
  project_name = $null
  api_port = $null
  note = 'Isolated Docker Compose smoke test: throwaway project name (renamehub-dep014-*), loopback port (default 18083), dedicated volumes, down -v afterwards; the real 18081 control plane and renamehub-m0-db-1 are untouched. The verified image tag may differ from the 0.1.0 image in the Docker bundle; rebuild the bundle from the final commit before candidate freeze.'
}
if ($dockerRun) {
  $dst = Read-TextAuto -Path (Join-Path $dockerRun.FullName 'summary.md')
  if ($dst) {
    if ($dst -match '\|\s*ImageTag\s*\|\s*(.+?)\s*\|') { $dockerVerifyInfo.image_tag = $Matches[1].Trim() }
    if ($dst -match '\|\s*ImageId\s*\|\s*(.+?)\s*\|') { $dockerVerifyInfo.image_id = $Matches[1].Trim() }
    if ($dst -match '\|\s*ProjectName\s*\|\s*(.+?)\s*\|') { $dockerVerifyInfo.project_name = $Matches[1].Trim() }
    if ($dst -match '\|\s*ApiPort\s*\|\s*(.+?)\s*\|') { $dockerVerifyInfo.api_port = $Matches[1].Trim() }
  }
}
$tests.docker_verification = $dockerVerifyInfo

# Shell context-menu verification
$shellRun = Get-LatestEvidenceRun -RootRel 'artifacts/release/shell-verification'
$shellSummary = Get-EvidenceRunSummary -RunDir $shellRun
$tests.shell_verification = [ordered]@{
  path = 'artifacts/release/shell-verification'
  exists = [bool]($shellRun)
  run_id = $(if ($shellRun) { $shellRun.Name } else { $null })
  overall = $shellSummary.overall
  checks = $shellSummary.checks
  summary_file = $shellSummary.summary_file
  note = 'Classic Explorer context-menu registration / enumeration / invoke verification; see M0-D11 K-12 and the shell verification summary for the remaining multi-select/background/Win10 gaps.'
}

# LAN access switch verification (desktop/config layer)
$lanRun = Get-LatestEvidenceRun -RootRel 'artifacts/release/lan-access-verification'
$lanInfo = [ordered]@{
  path = 'artifacts/release/lan-access-verification'
  exists = [bool]($lanRun)
  run_id = $(if ($lanRun) { $lanRun.Name } else { $null })
  overall = $null
  cases = $null
  summary_file = $null
  note = 'Desktop/config LAN switch smoke test only; non-loopback Hub binding with auth/HTTPS is a round-2 workstream and was not part of this run.'
}
if ($lanRun) {
  $lsf = Join-Path $lanRun.FullName 'summary.md'
  if (Test-Path -LiteralPath $lsf -PathType Leaf) {
    $lanInfo.summary_file = (Get-RelativePath -Base $repoRoot -Full $lsf)
    $lst = Read-TextAuto -Path $lsf
    if ($lst) {
      if ($lst -match 'Result:\s*\*\*(PASS|FAIL)\*\*') { $lanInfo.overall = $Matches[1] }
      if ($lst -match '\((\d+)/(\d+) cases passed\)') { $lanInfo.cases = $Matches[1] + '/' + $Matches[2] }
    }
  }
}
$tests.lan_access_verification = $lanInfo

# Signing readiness (self-signed TEST certificate workflow; not a release signature)
$signingRun = Get-LatestEvidenceRun -RootRel 'artifacts/release/signing-verification'
$signingInfo = [ordered]@{
  path = 'artifacts/release/signing-verification'
  exists = [bool]($signingRun)
  run_id = $(if ($signingRun) { $signingRun.Name } else { $null })
  script = 'scripts/sign-windows-release.ps1'
  guide = 'packaging/windows/SIGNING.md'
  test_only = $null
  release_signature = $null
  certificate_subject = $null
  certificate_thumbprint = $null
  files_signed = $null
  files_timestamped = $null
  originals_unchanged = $null
  trust_test_authenticode = $null
  overall = $null
  record_file = $null
  note = 'Self-signed TEST certificate workflow validation only (test_only=true, release_signature=false); the current packages remain unsigned-test. A real code-signing certificate is still required for release.'
}
if ($signingRun) {
  $srf = Join-Path $signingRun.FullName 'signing-record.json'
  if (Test-Path -LiteralPath $srf -PathType Leaf) {
    $signingInfo.record_file = (Get-RelativePath -Base $repoRoot -Full $srf)
    try {
      $sr = Get-Content -LiteralPath $srf -Raw -Encoding UTF8 | ConvertFrom-Json
      $signingInfo.test_only = [bool]$sr.test_only
      $signingInfo.release_signature = [bool]$sr.release_signature
      if ($sr.certificate) {
        $signingInfo.certificate_subject = [string]$sr.certificate.subject
        $signingInfo.certificate_thumbprint = [string]$sr.certificate.thumbprint
      }
      $signedFiles = @($sr.files | Where-Object { $_.sign.signed -eq $true })
      $tsFiles = @($sr.files | Where-Object { $_.sign.timestamped -eq $true })
      $signingInfo.files_signed = [string]$signedFiles.Count + '/' + [string]@($sr.files).Count
      $signingInfo.files_timestamped = [string]$tsFiles.Count + '/' + [string]@($sr.files).Count
      $originalsOk = $true
      foreach ($o in @($sr.originals)) { if ($o.unchanged -ne $true) { $originalsOk = $false } }
      $signingInfo.originals_unchanged = $originalsOk
      if ($sr.trust_test) { $signingInfo.trust_test_authenticode = [string]$sr.trust_test.authenticode_with_trust }
      $signingInfo.overall = $(if (($signedFiles.Count -eq @($sr.files).Count) -and $originalsOk) { 'PASS' } else { 'FAIL' })
    } catch { }
  }
}
$tests.signing_verification = $signingInfo

# Derived provenance flags
# Pick the most recent install observation that recorded a Hub commit. File
# names sort lexically (e.g. "round1-final" after "final-e865951"), so use the
# recorded modified_at timestamp rather than iteration order.
$artifactCommit = $null
$artifactVersion = $null
$hubObservations = @($installInfo.observations | Where-Object { $_.hub -and $_.hub.commit } | Sort-Object { $_.modified_at } -Descending)
if ($hubObservations.Count -gt 0) {
  $artifactCommit = [string]$hubObservations[0].hub.commit
  $artifactVersion = [string]$hubObservations[0].hub.version
}
$binaryCommit = if ($artifactCommit) { $artifactCommit } elseif ($cmakeCommit) { $cmakeCommit } else { $null }
$binaryCommitSource = if ($artifactCommit) { 'install-verification hub logs + Hub /health' } elseif ($cmakeCommit) { 'build/CMakeCache.txt RH_GIT_COMMIT' } else { 'unknown' }
$effectiveBuildId = if ($binaryCommit) { $Version + '-' + $binaryCommit } else { $buildId }
$commitsAfterBinary = @()
if ($binaryCommit) {
  $gitExeForLog = Find-Exe -Name "git.exe"
  if ($gitExeForLog) {
    try {
      $rawLog = & $gitExeForLog -C $repoRoot log --format='%h %s' ($binaryCommit + '..HEAD') 2>$null
      $commitsAfterBinary = @($rawLog | Where-Object { $_ -and $_.Trim().Length -gt 0 } | ForEach-Object { $_.Trim() })
    } catch { $commitsAfterBinary = @() }
  }
}
$tests.test_runs_predate_head = $null
$tests.install_logs_predate_head = $null
if ($headTime) {
  if ($latestTestMtime) { $tests.test_runs_predate_head = ($latestTestMtime -lt $headTime.LocalDateTime) }
  if ($latestInstallActionMtime) { $tests.install_logs_predate_head = ($latestInstallActionMtime -lt $headTime.LocalDateTime) }
}

# --- Known issues / evidence ------------------------------------------------

$knownIssuesPath = Join-Path $repoRoot "artifacts\release\M0-D11-known-issues.md"
$gapListPath = Join-Path $repoRoot "artifacts\release\V1.0-gap-list.md"
$knownIssues = [ordered]@{
  path = "artifacts/release/M0-D11-known-issues.md"
  exists = $false
  sha256 = $null
  v1_gap_list = [ordered]@{ path = "artifacts/release/V1.0-gap-list.md"; exists = $false; sha256 = $null }
  note = "M0-D11 known issues / failures / untested items and V1.0 gap list; interim version updated by round-2 release ops (task-26), Lead finalizes after round-2 workstreams finish."
}
if (Test-Path -LiteralPath $knownIssuesPath -PathType Leaf) {
  $m = Get-FileMeta -RepoRoot $repoRoot -Path $knownIssuesPath
  $knownIssues.exists = $true
  $knownIssues.sha256 = $m.sha256
} else {
  $warnings.Add("M0-D11-known-issues.md is missing.")
  if ($Strict) { throw "artifacts/release/M0-D11-known-issues.md is missing." }
}
if (Test-Path -LiteralPath $gapListPath -PathType Leaf) {
  $m = Get-FileMeta -RepoRoot $repoRoot -Path $gapListPath
  $knownIssues.v1_gap_list.exists = $true
  $knownIssues.v1_gap_list.sha256 = $m.sha256
} else {
  $warnings.Add("V1.0-gap-list.md is missing.")
  if ($Strict) { throw "artifacts/release/V1.0-gap-list.md is missing." }
}

$evidenceDir = Join-Path $repoRoot "artifacts\release\evidence\C-RENAME-001"
$evidenceIndex = Join-Path $repoRoot "artifacts\release\evidence-index-final.md"
$evidenceCollection = Join-Path $evidenceDir "evidence-collection.json"
$evidence = [ordered]@{
  staging = "artifacts/release/evidence/C-RENAME-001/"
  exists = $(if (Test-Path -LiteralPath $evidenceDir -PathType Container) { $true } else { $false })
  index = "artifacts/release/evidence-index-final.md"
  index_exists = $(if (Test-Path -LiteralPath $evidenceIndex -PathType Leaf) { $true } else { $false })
  collection_manifest = "artifacts/release/evidence/C-RENAME-001/evidence-collection.json"
  collection_manifest_exists = $(if (Test-Path -LiteralPath $evidenceCollection -PathType Leaf) { $true } else { $false })
  note = "Local evidence staging only; not uploaded. Generate/populate with scripts/release-evidence.ps1; see evidence-index-final.md for included files, redactions and exclusions. The index records the manifest hash, so this manifest intentionally does not hash the index."
}

# --- Provenance / warnings --------------------------------------------------

$packageTimes = @()
foreach ($p in $packages) {
  if ($p.built_at) {
    try { $packageTimes += [DateTimeOffset]::Parse($p.built_at) } catch { }
  }
}
$minPkg = if ($packageTimes.Count -gt 0) { ($packageTimes | Sort-Object | Select-Object -First 1) } else { $null }
$maxPkg = if ($packageTimes.Count -gt 0) { ($packageTimes | Sort-Object | Select-Object -Last 1) } else { $null }
$packagesPredateHead = $null
if ($headTime -and $maxPkg) { $packagesPredateHead = ($maxPkg -lt $headTime) }

if ($packagesPredateHead -eq $true) {
  $warnings.Add("Windows/Docker packages were built before the current HEAD commit; rebuild from the final commit before candidate freeze.")
}
if ($git.dirty -eq $true) {
  $warnings.Add("Workspace is dirty (" + $git.dirty_file_count + " changed paths); do not freeze a candidate from a dirty workspace.")
}
if ($cmakeCommit -and $git.commit_short -and ($cmakeCommit -ne $git.commit_short)) {
  $warnings.Add("CMake cache RH_GIT_COMMIT=" + $cmakeCommit + " differs from HEAD " + $git.commit_short + "; rebuild C++ after final commit.")
}
if ($artifactCommit -and $git.commit_short -and ($artifactCommit -ne $git.commit_short)) {
  $afterText = if ($commitsAfterBinary.Count -gt 0) { ($commitsAfterBinary -join ' | ') } else { 'none' }
  $warnings.Add("Binary/build provenance: packages were built at binary commit " + $binaryCommit + " while HEAD is " + $git.commit_short + ". Commits after the binary: " + $afterText + ". The MSI (built 18:26) already included the AllowSameVersionUpgrades wxs change that was committed later as 842e0c0; the workspace also contains uncommitted round-2 work. Rebuild all artifacts from the final clean commit before candidate freeze.")
}
if ($tests.test_runs_predate_head -eq $true) { $warnings.Add("Archived test run predates the current HEAD commit; rerun tests after final commit.") }
if ($tests.install_logs_predate_head -eq $true) { $warnings.Add("Install-verification logs predate the current HEAD commit; rerun install verification after final commit.") }

$msiObs = @($installInfo.observations | Where-Object { $_.kind -eq "msi-install" })
$msiFailed = @($msiObs | Where-Object { $_.result -eq "failed" })
if ($msiFailed.Count -gt 0) {
  $warnings.Add("MSI install log(s) show historical failed attempts (exit " + (($msiFailed | ForEach-Object { $_.exit_code }) -join ",") + "); root cause was local 360 active-defense interference (see M0-D11 F-01). Later MSI install/reinstall/uninstall runs succeeded; keep the historical failures on record.")
}

$provenance = [ordered]@{
  head_commit = $git.commit
  head_commit_short = $git.commit_short
  head_commit_time = $git.commit_time
  build_id = $buildId
  cmake_git_commit = $cmakeCommit
  artifact_commit_from_install_logs = $artifactCommit
  artifact_version_from_install_logs = $artifactVersion
  binary_commit = $binaryCommit
  binary_commit_source = $binaryCommitSource
  head_build_id = $buildId
  binary_build_id = $effectiveBuildId
  binary_commit_matches_head = $(if ($binaryCommit -and $git.commit_short) { ($binaryCommit -eq $git.commit_short) } else { $null })
  commits_after_binary = @($commitsAfterBinary)
  artifact_commit_matches_head = $(if ($artifactCommit -and $git.commit_short) { ($artifactCommit -eq $git.commit_short) } else { $null })
  packages_built_at_min = $(if ($minPkg) { $minPkg.ToString("yyyy-MM-ddTHH:mm:ssK") } else { $null })
  packages_built_at_max = $(if ($maxPkg) { $maxPkg.ToString("yyyy-MM-ddTHH:mm:ssK") } else { $null })
  packages_predate_head = $packagesPredateHead
  tests_predate_head = $tests.test_runs_predate_head
  install_logs_predate_head = $tests.install_logs_predate_head
  note = "如实记录本地产物与当前 HEAD 的时间/提交关系：Windows 包于 18:11-18:27 在二进制提交 2b278be 上构建（MSI 18:26 已含当时工作区的 AllowSameVersionUpgrades 修复，该修复于 18:40 提交为 842e0c0；HEAD 另含文档提交 936756d）；二进制提交之后没有业务代码变更进入 HEAD，但工作区 dirty（第 2 轮并行开发）。候选冻结前必须从最终干净提交一次性重建全部产物并重跑测试/安装验证。"
}

$signing['readiness'] = [ordered]@{
  script = 'scripts/sign-windows-release.ps1'
  guide = 'packaging/windows/SIGNING.md'
  formal_certificate_available = $false
  test_certificate_flow = $signingInfo
  note = '未签名测试包（unsigned-test）：当前无正式代码签名证书。自签名测试证书流程已用 scripts/sign-windows-release.ps1 -Action TestFlow 验证（7/7 签名+时间戳、临时信任后 Valid、原包哈希未变），但 test_only=true / release_signature=false，不是正式发布签名。证书到位后按 SIGNING.md 签副本/正式包并重生成 SHA256SUMS、SBOM、manifest、证据。'
}

# --- Assemble manifest ------------------------------------------------------

$manifest = [ordered]@{
  schema_version = "1.0"
  candidate_id = $CandidateId
  project = "RENAME"
  product = "RenameHub"
  version = $Version
  git = [ordered]@{
    commit = $git.commit
    commit_short = $git.commit_short
    commit_time = $git.commit_time
    dirty = $git.dirty
    dirty_file_count = $git.dirty_file_count
    dirty_files = @($git.dirty_files)
    available = $git.available
  }
  build_id = $effectiveBuildId
  head_build_id = $buildId
  binary_build_id = $effectiveBuildId
  generated_at = $timestamp
  generated_by = "scripts/release-manifest.ps1"
  release_channel = "m0-test"
  toolchain = $toolchain
  components = $components
  packages = @($packages.ToArray())
  docker_bundle = $dockerBundle
  signing = $signing
  sbom = $sbom
  licenses = $licenses
  tests = $tests
  known_issues = $knownIssues
  evidence = $evidence
  provenance = $provenance
  warnings = @($warnings | Select-Object -Unique)
  notes = @(
    "候选 sha256 = 本 release-manifest.json 的 SHA256（见 release-manifest.sha256）；包体变化或清单变化必须换新候选。",
    "signing.status=unsigned-test：当前无代码签名证书，包体未签名；不得作为正式发布包。",
    "docker-compose.yml 与 DEPLOY-NOTES.txt 含部署口令：仅记录 SHA256/大小/时间，不读取/复制内容；仅本地留存，不随候选上传，建议脱敏后交付。",
    "SBOM 与 THIRD_PARTY_LICENSES.md 为草稿，需法务复核；未审查的许可证项已单列。",
    "本 manifest 不创建候选、不上传、不签字；verify/close/sign 由平台 qs/admin 完成。",
    "若工作区 dirty 或包体早于 HEAD，本清单如实记录；冻结候选前必须从最终提交重建并重跑。",
    "升级/降级：已执行 NSIS 原地覆盖重装、MSI 同版本 REINSTALL=ALL REINSTALLMODE=vomus、MSI 卸载与 NSIS 恢复；降级因无旧版本包记 SKIP，未伪造旧包；真实跨版本升级未测。",
    "Docker/Web：隔离 Compose 冒烟使用从 HEAD 源码重建的 renamehub-control-plane:0.1.0-r2；artifacts/docker-synology 中的 0.1.0 镜像 tar 仍为 14:18/76432bb 旧镜像，候选冻结前必须重建。",
    "便携/ZIP 验证脚本：scripts/verify-install-portable.ps1；签名就绪脚本：scripts/sign-windows-release.ps1；证据目录：artifacts/release/{install,portable,docker,shell,signing}-verification/。"
  )
}

$json = $manifest | ConvertTo-Json -Depth 24
try {
  $null = $json | ConvertFrom-Json
} catch {
  throw ("Generated manifest JSON failed validation: " + $_.Exception.Message)
}

if (-not (Test-Path -LiteralPath $releaseDir)) { New-Item -ItemType Directory -Force -Path $releaseDir | Out-Null }
$manifestPath = Join-Path $releaseDir "release-manifest.json"
Write-Utf8NoBom -Path $manifestPath -Text $json
$manifestSha = Get-Sha256Lower -Path $manifestPath
$shaPath = Join-Path $releaseDir "release-manifest.sha256"
Write-Utf8NoBom -Path $shaPath -Text ($manifestSha + "  release-manifest.json`n")

# --- Summary ----------------------------------------------------------------

Write-Host ""
Write-Host "RELEASE_MANIFEST_OK" -ForegroundColor Green
Write-Host ("  Candidate      : " + $CandidateId)
Write-Host ("  Version        : " + $Version + "  build_id=" + $effectiveBuildId + "  (HEAD build_id=" + $buildId + ")")
Write-Host ("  Git            : " + $(if ($git.commit) { $git.commit_short + " (" + $git.commit_time + ")" } else { "unknown" }) + $(if ($git.dirty) { "  DIRTY(" + $git.dirty_file_count + ")" } else { "  clean" }))
Write-Host ("  Packages       : " + $packages.Count + " (win present=" + $(if ($allWinPresent) { "yes" } else { "no" }) + ", docker skipped=" + $SkipDocker + ")")
Write-Host ("  Signing        : " + $signing.status)
Write-Host ("  SBOM           : " + $(if ($sbom.exists) { $sbom.path + " sha256=" + $sbom.sha256 } else { "MISSING" }))
Write-Host ("  Licenses       : " + $(if ($licenses.exists) { $licenses.path + " sha256=" + $licenses.sha256 } else { "MISSING" }))
Write-Host ("  Manifest       : " + $manifestPath)
Write-Host ("  Manifest SHA256: " + $manifestSha)
Write-Host ("  Manifest .sha  : " + $shaPath)
if ($warnings.Count -gt 0) {
  Write-Host ("  Warnings       : " + $warnings.Count) -ForegroundColor Yellow
  foreach ($w in ($warnings | Select-Object -Unique)) { Write-Host ("    - " + $w) -ForegroundColor Yellow }
}
Write-Host "  Note           : Local manifest only; no candidate created, no upload, no signing."
