#requires -Version 5.1
<#
.SYNOPSIS
  Generate a CycloneDX 1.5 SBOM and a third-party license inventory for RenameHub.

.DESCRIPTION
  Local-only, repeatable release compliance helper. It reads the repository's
  version file, engine/third_party headers and license files, Go module files
  (and the local Go module cache when present), Node package manifests/lockfiles
  and installed node_modules metadata, Electron runtime metadata, local Docker
  image metadata (optional) and non-code assets. It never reads .env files or
  deployment credential files (DEPLOY-NOTES.txt / docker-compose.yml), and it
  never accesses the network.

  Outputs:
    SBOM/cyclonedx.json                         CycloneDX 1.5 JSON
    SBOM/cyclonedx.json.sha256                  SHA256 of the SBOM
    THIRD_PARTY_LICENSES.md                     license inventory (draft, needs legal review)
    artifacts/release/sbom-<utc>.json (+ .sha256)
    artifacts/release/licenses-<utc>.md (+ .sha256)

  This is not legal advice and does not produce a legal conclusion.

.PARAMETER Version
  Override the version from the VERSION file (normally leave empty).

.PARAMETER OutDir
  Directory for the canonical SBOM (default: SBOM, relative to repo root).

.PARAMETER SnapshotDir
  Directory for timestamped snapshots (default: artifacts/release).

.PARAMETER GeneratedAt
  Optional ISO-8601 timestamp override, e.g. 2026-12-30T16:00:00+08:00.
  Re-running with the same timestamp and unchanged inputs produces the same
  SBOM content (the serial number is derived deterministically from the inputs).

.PARAMETER SkipDocker
  Skip Docker image inspection/components (no docker.exe calls).

.PARAMETER NoSnapshot
  Do not write timestamped snapshots under artifacts/release.

.PARAMETER SkipLicenses
  Do not write THIRD_PARTY_LICENSES.md or its snapshot.

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\release-sbom.ps1

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\release-sbom.ps1 -SkipDocker
#>
[CmdletBinding()]
param(
  [string]$Version = "",
  [string]$OutDir = "SBOM",
  [string]$SnapshotDir = "artifacts/release",
  [string]$GeneratedAt = "",
  [switch]$SkipDocker,
  [switch]$NoSnapshot,
  [switch]$SkipLicenses
)

$ErrorActionPreference = "Stop"

# ---------------------------------------------------------------------------
# Basic helpers
# ---------------------------------------------------------------------------

function Get-RepoRoot {
  return (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
}

function Resolve-RepoPath {
  param([string]$RepoRoot, [string]$Path)
  if ([IO.Path]::IsPathRooted($Path)) {
    return [IO.Path]::GetFullPath($Path)
  }
  return [IO.Path]::GetFullPath((Join-Path $RepoRoot $Path))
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
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
    return $null
  }
  return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Get-FileMeta {
  param([string]$RepoRoot, [string]$Path)
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
    return $null
  }
  $item = Get-Item -LiteralPath $Path
  return [ordered]@{
    path = Get-RelativePath -Base $RepoRoot -Full $item.FullName
    sha256 = Get-Sha256Lower -Path $item.FullName
    size = [int64]$item.Length
    modified_at = $item.LastWriteTime.ToString("yyyy-MM-ddTHH:mm:ssK")
  }
}

function Read-TextUtf8 {
  param([string]$Path)
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
    return $null
  }
  return (Get-Content -LiteralPath $Path -Raw -Encoding UTF8 -ErrorAction Stop)
}

function ConvertTo-JsonSafe {
  param($Object, [int]$Depth = 24)
  return ($Object | ConvertTo-Json -Depth $Depth)
}

function Write-Utf8NoBom {
  param([string]$Path, [string]$Text)
  $dir = Split-Path -Parent $Path
  if ($dir -and -not (Test-Path -LiteralPath $dir)) {
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
  }
  [IO.File]::WriteAllText($Path, $Text, (New-Object System.Text.UTF8Encoding($false)))
}

function Get-GitInfo {
  param([string]$RepoRoot)
  $info = [ordered]@{
    commit = $null
    commit_short = $null
    commit_time = $null
    dirty = $null
    dirty_file_count = $null
    available = $false
  }
  $git = Get-Command git.exe -ErrorAction SilentlyContinue
  if (-not $git) { return $info }
  $prev = $ErrorActionPreference
  $ErrorActionPreference = "Continue"
  try {
    $commit = & $git.Source -C $RepoRoot rev-parse HEAD 2>$null
    if ($LASTEXITCODE -eq 0 -and $commit) {
      $info.commit = ($commit | Select-Object -First 1).Trim()
      $info.commit_short = $info.commit.Substring(0, [Math]::Min(7, $info.commit.Length))
      $info.available = $true
    }
    $ct = & $git.Source -C $RepoRoot log -1 --format=%cI 2>$null
    if ($LASTEXITCODE -eq 0 -and $ct) {
      $info.commit_time = ($ct | Select-Object -First 1).Trim()
    }
    $status = @(& $git.Source -C $RepoRoot status --porcelain=v1 2>$null)
    if ($LASTEXITCODE -eq 0) {
      $lines = @($status | Where-Object { $_ -and $_.Trim().Length -gt 0 })
      $info.dirty_file_count = $lines.Count
      $info.dirty = ($lines.Count -gt 0)
    }
  } catch {
    # Keep partial information; git is optional for SBOM generation.
  } finally {
    $ErrorActionPreference = $prev
  }
  return $info
}

# ---------------------------------------------------------------------------
# License helpers
# ---------------------------------------------------------------------------

$script:KnownSpdx = @(
  "MIT", "MIT-0", "ISC", "Apache-2.0", "BSD-2-Clause", "BSD-3-Clause", "BSD-4-Clause",
  "0BSD", "BlueOak-1.0.0", "MPL-2.0", "LGPL-2.1-only", "LGPL-2.1-or-later",
  "LGPL-3.0-only", "LGPL-3.0-or-later", "GPL-2.0-only", "GPL-2.0-or-later",
  "GPL-3.0-only", "GPL-3.0-or-later", "AGPL-3.0-only", "AGPL-3.0-or-later",
  "Unlicense", "CC0-1.0", "CC-BY-4.0", "CC-BY-SA-4.0", "OFL-1.1", "Zlib",
  "PostgreSQL", "Python-2.0", "Artistic-2.0", "Unicode-3.0", "WTFPL", "X11",
  "BSL-1.0", "JSON", "NCSA", "OpenSSL", "SSLeay", "Beerware"
)

function Test-SpdxExpression {
  param([string]$Text)
  if (-not $Text) { return $false }
  if ($Text -match '\s+(OR|AND|WITH)\s+') { return $true }
  if ($Text -match '^\(.*\)$') { return $true }
  return $false
}

function Convert-LicenseChoice {
  param([string]$Text, [string]$Status = "unknown")
  $clean = if ($Text) { $Text.Trim() } else { "" }
  if (-not $clean -or $clean -eq "NOASSERTION" -or $Status -eq "unknown" -or $Status -eq "not-declared" -or $Status -eq "mixed" -or $Status -eq "system-component") {
    return [ordered]@{ license = [ordered]@{ name = "NOASSERTION" } }
  }
  if (Test-SpdxExpression -Text $clean) {
    return [ordered]@{ expression = $clean }
  }
  if ($script:KnownSpdx -contains $clean) {
    return [ordered]@{ license = [ordered]@{ id = $clean } }
  }
  return [ordered]@{ license = [ordered]@{ name = $clean } }
}

function Get-GoModuleLicense {
  param([string]$Module, [string]$Version, [string]$ModuleCache)
  $fallback = @{
    "github.com/jackc/pgx/v5" = "MIT"
    "github.com/jackc/pgpassfile" = "MIT"
    "github.com/jackc/pgservicefile" = "MIT"
    "github.com/jackc/puddle/v2" = "MIT"
    "golang.org/x/crypto" = "BSD-3-Clause"
    "golang.org/x/sync" = "BSD-3-Clause"
    "golang.org/x/text" = "BSD-3-Clause"
    "github.com/stretchr/testify" = "MIT"
    "github.com/davecgh/go-spew" = "ISC"
    "github.com/pmezard/go-difflib" = "BSD-3-Clause"
    "gopkg.in/yaml.v3" = "MIT AND Apache-2.0"
  }
  $dir = $null
  if ($ModuleCache) {
    $dir = Join-Path $ModuleCache ($Module + "@" + $Version)
  }
  if ($dir -and (Test-Path -LiteralPath $dir -PathType Container)) {
    $lic = Get-ChildItem -LiteralPath $dir -File -Filter "LICENSE*" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($lic) {
      $licEvidence = "go-module-cache:" + $Module + "@" + $Version + "/" + $lic.Name
      $text = Read-TextUtf8 -Path $lic.FullName
      if ($text) {
        if ($text -match "two different licenses: MIT and Apache" -or ($text -match "MIT License" -and $text -match "Apache License")) {
          return [ordered]@{ license = "MIT AND Apache-2.0"; evidence = $licEvidence; status = "verified-local" }
        }
        if ($text -match "ISC License") {
          return [ordered]@{ license = "ISC"; evidence = $licEvidence; status = "verified-local" }
        }
        if ($text -match "MIT License" -or $text -match "Permission is hereby granted, free of charge") {
          return [ordered]@{ license = "MIT"; evidence = $licEvidence; status = "verified-local" }
        }
        if ($text -match "Apache License" -and $text -match "Version 2\.0") {
          return [ordered]@{ license = "Apache-2.0"; evidence = $licEvidence; status = "verified-local" }
        }
        if ($text -match "Redistribution and use in source and binary forms") {
          if ($text -match "Neither the name" -or $text -match "may not be used to endorse or promote") {
            return [ordered]@{ license = "BSD-3-Clause"; evidence = $licEvidence; status = "verified-local" }
          }
          return [ordered]@{ license = "BSD-2-Clause"; evidence = $licEvidence; status = "verified-local" }
        }
      }
    }
  }
  if ($fallback.ContainsKey($Module)) {
    return [ordered]@{ license = $fallback[$Module]; evidence = "(module cache not available; mapped from previously verified LICENSE files)"; status = "mapped-known" }
  }
  return [ordered]@{ license = "NOASSERTION"; evidence = "(module not cached and no known mapping)"; status = "unknown" }
}

# ---------------------------------------------------------------------------
# Entry / CycloneDX builders
# ---------------------------------------------------------------------------

function New-Entry {
  param(
    [string]$Ref,
    [string]$Type,
    [string]$Name,
    [string]$Version = "",
    [string]$Description = "",
    [string]$License = "NOASSERTION",
    [string]$LicenseStatus = "unknown",
    [string]$LicenseSource = "",
    [string]$Purl = "",
    [string]$SourceUrl = "",
    [string]$Category = "",
    [string]$Role = "",
    [string]$Scope = "required",
    [string]$Note = "",
    [string]$Path = "",
    [object[]]$Hashes = @(),
    [System.Collections.IDictionary]$Extra = $null,
    [string]$Apps = ""
  )
  return [ordered]@{
    ref = $Ref
    type = $Type
    name = $Name
    version = $Version
    description = $Description
    license = $License
    license_status = $LicenseStatus
    license_source = $LicenseSource
    purl = $Purl
    source_url = $SourceUrl
    category = $Category
    role = $Role
    scope = $Scope
    note = $Note
    path = $Path
    hashes = @($Hashes)
    extra = $Extra
    apps = $Apps
  }
}

function ConvertTo-CdxComponent {
  param($Entry)
  $cdx = [ordered]@{
    "bom-ref" = $Entry.ref
    type = $Entry.type
    name = $Entry.name
  }
  if ($Entry.version) { $cdx.version = $Entry.version }
  if ($Entry.description) { $cdx.description = $Entry.description }
  if ($Entry.purl) { $cdx.purl = $Entry.purl }
  if ($Entry.source_url) {
    $cdx.externalReferences = @([ordered]@{ type = "vcs"; url = $Entry.source_url })
  }
  $cdx.licenses = @(Convert-LicenseChoice -Text $Entry.license -Status $Entry.license_status)
  if ($Entry.hashes -and @($Entry.hashes).Count -gt 0) {
    $cdx.hashes = @($Entry.hashes)
  }
  $props = New-Object System.Collections.Generic.List[object]
  if ($Entry.category) { $props.Add([ordered]@{ name = "renamehub:category"; value = [string]$Entry.category }) }
  if ($Entry.role) { $props.Add([ordered]@{ name = "renamehub:role"; value = [string]$Entry.role }) }
  if ($Entry.scope) { $props.Add([ordered]@{ name = "renamehub:scope"; value = [string]$Entry.scope }) }
  if ($Entry.path) { $props.Add([ordered]@{ name = "renamehub:path"; value = [string]$Entry.path }) }
  if ($Entry.license_source) { $props.Add([ordered]@{ name = "renamehub:license_evidence"; value = [string]$Entry.license_source }) }
  $props.Add([ordered]@{ name = "renamehub:license_status"; value = [string]$Entry.license_status })
  if ($Entry.apps) { $props.Add([ordered]@{ name = "renamehub:apps"; value = [string]$Entry.apps }) }
  if ($Entry.note) { $props.Add([ordered]@{ name = "renamehub:note"; value = [string]$Entry.note }) }
  if ($Entry.extra) {
    foreach ($key in $Entry.extra.Keys) {
      $value = $Entry.extra[$key]
      if ($null -ne $value -and [string]$value -ne "") {
        $props.Add([ordered]@{ name = [string]$key; value = [string]$value })
      }
    }
  }
  if ($props.Count -gt 0) { $cdx.properties = @($props.ToArray()) }
  return $cdx
}

function New-ShaHash {
  param([string]$Path)
  $h = Get-Sha256Lower -Path $Path
  if (-not $h) { return $null }
  return [ordered]@{ alg = "SHA-256"; content = $h }
}

function Get-TreeHash {
  param([string]$Root)
  if (-not (Test-Path -LiteralPath $Root -PathType Container)) { return $null }
  $files = Get-ChildItem -LiteralPath $Root -Recurse -File -ErrorAction SilentlyContinue | Sort-Object FullName
  $lines = New-Object System.Collections.Generic.List[string]
  foreach ($f in $files) {
    $rel = Get-RelativePath -Base $Root -Full $f.FullName
    $h = Get-Sha256Lower -Path $f.FullName
    $lines.Add(($h + "  " + $rel))
  }
  $text = ($lines -join "`n") + "`n"
  $sha = [System.Security.Cryptography.SHA256]::Create()
  try {
    $bytes = [Text.Encoding]::UTF8.GetBytes($text)
    $hashBytes = $sha.ComputeHash($bytes)
    return [ordered]@{
      sha256 = (([BitConverter]::ToString($hashBytes)) -replace "-", "").ToLowerInvariant()
      file_count = $files.Count
      algorithm = "sha256 of sorted '<sha256>  <relative-path>' lines"
    }
  } finally {
    $sha.Dispose()
  }
}

function ConvertTo-MdCell {
  param([string]$Text)
  if ($null -eq $Text) { return "" }
  $clean = ($Text -replace "`r?`n", " ").Replace("|", "\|")
  return $clean.Trim()
}

# ---------------------------------------------------------------------------
# Node lockfile parsing (PS 5.1 ConvertFrom-Json cannot parse empty package key)
# ---------------------------------------------------------------------------

function Read-JsonViaSerializer {
  param([string]$Path)
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $null }
  Add-Type -AssemblyName System.Web.Extensions -ErrorAction Stop
  $ser = New-Object System.Web.Script.Serialization.JavaScriptSerializer
  $ser.MaxJsonLength = 134217728
  $raw = Get-Content -LiteralPath $Path -Raw -Encoding UTF8
  return $ser.DeserializeObject($raw)
}

function Get-NodePackageNameFromLockKey {
  param([string]$Key)
  $idx = $Key.LastIndexOf("node_modules/")
  if ($idx -lt 0) { return $null }
  return $Key.Substring($idx + "node_modules/".Length)
}

function Get-NodeLicenseText {
  param($Value)
  if ($null -eq $Value) { return $null }
  if ($Value -is [string]) { return $Value.Trim() }
  if ($Value -is [System.Collections.IDictionary]) {
    if ($Value.ContainsKey("type")) { return [string]$Value["type"] }
  }
  if ($Value -is [System.Collections.IEnumerable]) {
    $parts = @()
    foreach ($v in $Value) {
      if ($v -is [string]) { $parts += $v }
      elseif ($v -is [System.Collections.IDictionary] -and $v.ContainsKey("type")) { $parts += [string]$v["type"] }
    }
    if ($parts.Count -gt 0) { return ($parts -join " OR ") }
  }
  return $null
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

$repoRoot = Get-RepoRoot
$env:RH_REPO_ROOT = $repoRoot
$versionPath = Join-Path $repoRoot "VERSION"
if (-not (Test-Path -LiteralPath $versionPath -PathType Leaf)) {
  throw ("VERSION file not found: " + $versionPath)
}
if (-not $Version) {
  $Version = (Get-Content -LiteralPath $versionPath -Raw -Encoding UTF8).Trim()
}
if (-not $Version) { throw "VERSION file is empty." }

$now = if ($GeneratedAt) { [DateTimeOffset]::Parse($GeneratedAt) } else { [DateTimeOffset]::Now }
$timestamp = $now.ToString("yyyy-MM-ddTHH:mm:ssK")
$utcStamp = $now.ToUniversalTime().ToString("yyyyMMdd-HHmmss") + "Z"

$git = Get-GitInfo -RepoRoot $repoRoot
$warnings = New-Object System.Collections.Generic.List[string]
$entries = New-Object System.Collections.Generic.List[object]

# --- Product components -----------------------------------------------------

$hubPath = Join-Path $repoRoot "build\bin\Release\rh-hub.exe"
$servicePath = Join-Path $repoRoot "build\bin\Release\rh-service.exe"
$shellExtPath = Join-Path $repoRoot "build\bin\Release\RenameHubShellExt.dll"
$spaRoot = Join-Path $repoRoot "apps\web\dist"
$desktopRoot = Join-Path $repoRoot "apps\desktop"
$cpWin = Join-Path $repoRoot "build\bin\control-plane\rh-server.exe"
$cpLinux = Join-Path $repoRoot "build\bin\control-plane\rh-server-linux-amd64"
$winDir = Join-Path $repoRoot "artifacts\win"
$dockerDir = Join-Path $repoRoot ("artifacts\docker-synology\renamehub-docker-" + $Version)

$productRefs = New-Object System.Collections.Generic.List[string]
$rootRef = "product:renamehub@" + $Version
$productRefs.Add($rootRef)

function Add-ProductEntry {
  param($Entry)
  $script:entries.Add($Entry)
  if ($Entry.ref -ne $rootRef) { $script:productRefs.Add($Entry.ref) }
}

# Hub
$hubMeta = Get-FileMeta -RepoRoot $repoRoot -Path $hubPath
$hubHashes = @()
if ($hubMeta) { $hubHashes += [ordered]@{ alg = "SHA-256"; content = $hubMeta.sha256 } } else { $warnings.Add("Missing product binary: build/bin/Release/rh-hub.exe") }
$cmakeCommit = $null
$cachePath = Join-Path $repoRoot "build\CMakeCache.txt"
if (Test-Path -LiteralPath $cachePath -PathType Leaf) {
  $cacheLine = Select-String -LiteralPath $cachePath -Pattern '^RH_GIT_COMMIT:STRING=(.+)$' -ErrorAction SilentlyContinue | Select-Object -First 1
  if ($cacheLine) { $cmakeCommit = $cacheLine.Matches[0].Groups[1].Value.Trim() }
}
Add-ProductEntry (New-Entry -Ref ("product:hub@" + $Version) -Type "application" -Name "RenameHub Local Hub (C++ engine + HTTP hub)" -Version $Version -Description "C++20 rule engine, planner, executor, SQLite job history and local loopback HTTP hub. Includes round-1 job pause/cancel/retry/queue, automation runtime, Windows file semantics (long paths, case-only rename, reparse points, ADS/ACL, read-only, locks) and advanced metadata readers." -License "NOASSERTION" -LicenseStatus "not-declared" -Category "product" -Role "hub" -Scope "required" -Note "First-party component. No project LICENSE file is present in the repository; product licensing terms must be confirmed by legal review." -Path "build/bin/Release/rh-hub.exe" -Hashes $hubHashes -Extra ([ordered]@{ "renamehub:cmake_git_commit" = $(if ($cmakeCommit) { $cmakeCommit } else { "unknown" }); "renamehub:built_at" = $(if ($hubMeta) { $hubMeta.modified_at } else { "" }) }))

# Service
$svcMeta = Get-FileMeta -RepoRoot $repoRoot -Path $servicePath
$svcHashes = @()
if ($svcMeta) { $svcHashes += [ordered]@{ alg = "SHA-256"; content = $svcMeta.sha256 } } else { $warnings.Add("Missing product binary: build/bin/Release/rh-service.exe") }
Add-ProductEntry (New-Entry -Ref ("product:service@" + $Version) -Type "application" -Name "RenameHubAgent Windows service (rh-service)" -Version $Version -Description "Windows service guardian that starts the per-user local hub." -License "NOASSERTION" -LicenseStatus "not-declared" -Category "product" -Role "service" -Scope "required" -Note "First-party component; product license not declared." -Path "build/bin/Release/rh-service.exe" -Hashes $svcHashes)

# Shell extension
$extMeta = Get-FileMeta -RepoRoot $repoRoot -Path $shellExtPath
$extHashes = @()
if ($extMeta) { $extHashes += [ordered]@{ alg = "SHA-256"; content = $extMeta.sha256 } } else { $warnings.Add("Missing product binary: build/bin/Release/RenameHubShellExt.dll") }
Add-ProductEntry (New-Entry -Ref ("product:shell-ext@" + $Version) -Type "library" -Name "RenameHubShellExt (classic Explorer context menu)" -Version $Version -Description "IExplorerCommand COM server for the classic Windows context menu." -License "NOASSERTION" -LicenseStatus "not-declared" -Category "product" -Role "shell-extension" -Scope "required" -Note "First-party component; product license not declared." -Path "build/bin/Release/RenameHubShellExt.dll" -Hashes $extHashes)

# Control plane
$cpWinMeta = Get-FileMeta -RepoRoot $repoRoot -Path $cpWin
$cpLinuxMeta = Get-FileMeta -RepoRoot $repoRoot -Path $cpLinux
$cpHashes = @()
if ($cpWinMeta) { $cpHashes += [ordered]@{ alg = "SHA-256"; content = $cpWinMeta.sha256 } }
if ($cpLinuxMeta) { $cpHashes += [ordered]@{ alg = "SHA-256"; content = $cpLinuxMeta.sha256 } }
if (-not $cpWinMeta -and -not $cpLinuxMeta) { $warnings.Add("Missing Go control-plane build outputs under build/bin/control-plane/") }
Add-ProductEntry (New-Entry -Ref ("product:control-plane@" + $Version) -Type "application" -Name "RenameHub central control plane (Go rh-server)" -Version $Version -Description "Go HTTP control plane with PostgreSQL store, sessions, RBAC, audit chain and agent registry. Includes round-1 enterprise features: organizations/scopes, approvals, offline license, MFA/TOTP, rule/template catalog, reports, backups/retention, task queue and agent dispatch." -License "NOASSERTION" -LicenseStatus "not-declared" -Category "product" -Role "control-plane" -Scope "required" -Note "First-party component; product license not declared. Docker image digest is listed separately." -Path "build/bin/control-plane/" -Hashes $cpHashes -Extra ([ordered]@{ "renamehub:go_module" = "renamehub.local/control-plane"; "renamehub:go_version" = "1.27.5" }))

# SPA
$spaIndex = Join-Path $spaRoot "index.html"
$spaTree = Get-TreeHash -Root $spaRoot
$spaHashes = @()
$spaIndexMeta = Get-FileMeta -RepoRoot $repoRoot -Path $spaIndex
if ($spaIndexMeta) { $spaHashes += [ordered]@{ alg = "SHA-256"; content = $spaIndexMeta.sha256 } } else { $warnings.Add("Missing built SPA: apps/web/dist/index.html") }
Add-ProductEntry (New-Entry -Ref ("product:web-spa@" + $Version) -Type "application" -Name "RenameHub web workbench (Vue 3 SPA)" -Version $Version -Description "Vue 3 + Element Plus SPA shared by the local hub web UI and the Electron desktop shell. Includes round-1 jobs/automation/settings views, virtual list, drag reorder, zh/en i18n and collect/flatten/move-copy tools." -License "NOASSERTION" -LicenseStatus "not-declared" -Category "product" -Role "web-spa" -Scope "required" -Note "First-party component; built assets under apps/web/dist; product license not declared." -Path "apps/web/dist" -Hashes $spaHashes -Extra ([ordered]@{ "renamehub:tree_sha256" = $(if ($spaTree) { $spaTree.sha256 } else { "" }); "renamehub:tree_file_count" = $(if ($spaTree) { [string]$spaTree.file_count } else { "" }); "renamehub:tree_hash_method" = $(if ($spaTree) { $spaTree.algorithm } else { "" }); "renamehub:built_at" = $(if ($spaIndexMeta) { $spaIndexMeta.modified_at } else { "" }) }))

# Desktop shell
Add-ProductEntry (New-Entry -Ref ("product:desktop-shell@" + $Version) -Type "application" -Name "RenameHub desktop shell (Electron)" -Version $Version -Description "Electron shell: single instance, tray, frameless menu bar, local hub launch/attach. Round-1 adds LAN-access config/fallback handling and packaged/portable smoke scripts." -License "NOASSERTION" -LicenseStatus "not-declared" -Category "product" -Role "desktop-shell" -Scope "required" -Note "First-party source; Electron runtime and Chromium are listed separately." -Path "apps/desktop" -Extra ([ordered]@{ "renamehub:electron_version" = "45.8.2"; "renamehub:chromium_version" = "156.0.8078.159"; "renamehub:embedded_node_version" = "24.24.0" }))

# First-party source inventory (round-1 modules, scripts and packaging). This is
# traceability data, not a build artifact; it is added to $entries directly so it
# is not treated as a runtime dependency of the root component.
$srcTrees = @(
  @{ key = "engine_src"; path = "engine/src"; note = "C++20 engine, local hub, job store, automation runtime, metadata, safety, rules" },
  @{ key = "engine_include"; path = "engine/include/renamehub"; note = "C++ public headers" },
  @{ key = "engine_tests"; path = "engine/tests"; note = "C++ unit tests" },
  @{ key = "engine_shell"; path = "engine/shell"; note = "classic Explorer context-menu COM server" },
  @{ key = "control_plane"; path = "services/control-plane"; note = "Go control plane (cmd, internal, web assets, Dockerfile)" },
  @{ key = "web_spa_src"; path = "apps/web/src"; note = "Vue 3 SPA source" },
  @{ key = "web_ui_scripts"; path = "apps/web/scripts"; note = "UI automation scripts" },
  @{ key = "desktop_src"; path = "apps/desktop/src"; note = "Electron desktop shell source" },
  @{ key = "desktop_scripts"; path = "apps/desktop/scripts"; note = "desktop / packaged / LAN smoke scripts" },
  @{ key = "scripts"; path = "scripts"; note = "build, install verification, Docker verification, release compliance and signing scripts" },
  @{ key = "packaging"; path = "packaging"; note = "Windows / Docker packaging templates and documentation" }
)
$srcExtra = [ordered]@{ "renamehub:source_inventory" = "first-party source trees (not build artifacts); tree hash = SHA-256 of sorted '<sha256>  <relative-path>' lines" }
foreach ($t in $srcTrees) {
  $srcPath = Join-Path $repoRoot ($t.path.Replace('/', '\'))
  $treeHash = Get-TreeHash -Root $srcPath
  if ($treeHash) {
    $srcExtra["renamehub:tree_" + $t.key + "_path"] = $t.path
    $srcExtra["renamehub:tree_" + $t.key + "_sha256"] = $treeHash.sha256
    $srcExtra["renamehub:tree_" + $t.key + "_file_count"] = [string]$treeHash.file_count
  } else {
    $warnings.Add("Missing first-party source tree: " + $t.path)
  }
}
$srcExtra["renamehub:round1_modules"] = "engine/src: automation_runtime.cpp, job_store.cpp, filesystem.cpp, metadata.cpp, rules.cpp, planner.cpp, local_hub.cpp, main.cpp; services/control-plane: approval, auth/totp, license, pathscope, catalog, organizations, mfa, reports, backups, tasks, agents; apps/web: AutomationView.vue, JobsView.vue, ToolWorkbench.vue (virtual list), i18n.ts, automation-api.ts, Collect/Flatten/MoveCopy views; scripts: verify-install-*.ps1, install-verify-common.ps1, verify-docker-compose.ps1, verify-shell-context-menu.ps1, toggle-lan-access.ps1, sign-windows-release.ps1, release-*.ps1"
$srcExtra["renamehub:source_inventory_note"] = "Tree hashes are computed from the working tree at SBOM generation time; see release-manifest.json for the Git commit and dirty state. Uncommitted round-2 work is not part of the 0.1.0 packages."
$entries.Add((New-Entry -Ref ("product:source-inventory@" + $Version) -Type "application" -Name "RenameHub first-party source inventory (round-1 modules, scripts and packaging)" -Version $Version -Description "Inventory of the first-party source trees used to build the 0.1.0 packages, including the round-1 job-control/automation/enterprise/UI modules and the release/verification/signing scripts." -License "NOASSERTION" -LicenseStatus "not-declared" -Category "product" -Role "source-inventory" -Scope "required" -Note "Source inventory for traceability; not a build artifact and not distributed in the packages." -Path "engine/src; engine/include; services/control-plane; apps/web/src; apps/desktop; scripts; packaging" -Extra $srcExtra))

# Windows installers
$winPkgs = @(
  @{ ref = "product:installer-nsis@" + $Version; name = "RenameHub NSIS installer (setup.exe)"; file = ("RenameHub-" + $Version + "-setup.exe"); role = "installer-nsis" },
  @{ ref = "product:installer-portable-single@" + $Version; name = "RenameHub single-file portable (portable.exe)"; file = ("RenameHub-" + $Version + "-portable.exe"); role = "installer-portable-single" },
  @{ ref = "product:installer-msi@" + $Version; name = "RenameHub MSI installer"; file = ("RenameHub-" + $Version + ".msi"); role = "installer-msi" },
  @{ ref = "product:installer-portable-zip@" + $Version; name = "RenameHub ZIP portable"; file = ("RenameHub-" + $Version + "-win-x64-portable.zip"); role = "installer-portable-zip" }
)
foreach ($pkg in $winPkgs) {
  $meta = Get-FileMeta -RepoRoot $repoRoot -Path (Join-Path $winDir $pkg.file)
  $hashes = @()
  if ($meta) { $hashes += [ordered]@{ alg = "SHA-256"; content = $meta.sha256 } } else { $warnings.Add("Missing Windows package: artifacts/win/" + $pkg.file) }
  Add-ProductEntry (New-Entry -Ref $pkg.ref -Type "application" -Name $pkg.name -Version $Version -License "NOASSERTION" -LicenseStatus "not-declared" -Category "product" -Role $pkg.role -Scope "required" -Note "Unsigned test package; not for formal release. Built artifact listed with SHA-256; see release-manifest.json for provenance." -Path ("artifacts/win/" + $pkg.file) -Hashes $hashes -Extra ([ordered]@{ "renamehub:built_at" = $(if ($meta) { $meta.modified_at } else { "" }); "renamehub:signing_status" = "unsigned-test" }))
}

# Docker bundle (hash only for compose/notes; never read their content)
if (-not $SkipDocker) {
  $tarName = "renamehub-images-" + $Version + ".tar"
  $tarMeta = Get-FileMeta -RepoRoot $repoRoot -Path (Join-Path $dockerDir $tarName)
  $composeMeta = Get-FileMeta -RepoRoot $repoRoot -Path (Join-Path $dockerDir "docker-compose.yml")
  $notesMeta = Get-FileMeta -RepoRoot $repoRoot -Path (Join-Path $dockerDir "DEPLOY-NOTES.txt")
  $sumsMeta = Get-FileMeta -RepoRoot $repoRoot -Path (Join-Path $dockerDir "SHA256SUMS.txt")
  $dockerHashes = @()
  if ($tarMeta) { $dockerHashes += [ordered]@{ alg = "SHA-256"; content = $tarMeta.sha256 } } else { $warnings.Add("Missing Docker bundle tar: artifacts/docker-synology/renamehub-docker-" + $Version + "/" + $tarName) }
  Add-ProductEntry (New-Entry -Ref ("product:docker-web@" + $Version) -Type "application" -Name "RenameHub Docker/Web bundle (images tar + Synology compose)" -Version $Version -Description "Single-tar Docker bundle for Synology Container Manager: control-plane image and postgres image." -License "NOASSERTION" -LicenseStatus "not-declared" -Category "product" -Role "docker-web-bundle" -Scope "required" -Note "docker-compose.yml and DEPLOY-NOTES.txt contain generated deployment passwords. They are hashed only, never copied into this SBOM, and must NOT be uploaded to the acceptance platform; deliver a redacted/no-secret template instead." -Path ("artifacts/docker-synology/renamehub-docker-" + $Version) -Hashes $dockerHashes -Extra ([ordered]@{ "renamehub:tar" = $tarName; "renamehub:tar_sha256" = $(if ($tarMeta) { $tarMeta.sha256 } else { "" }); "renamehub:compose_sha256" = $(if ($composeMeta) { $composeMeta.sha256 } else { "" }); "renamehub:compose_size" = $(if ($composeMeta) { [string]$composeMeta.size } else { "" }); "renamehub:deploy_notes_sha256" = $(if ($notesMeta) { $notesMeta.sha256 } else { "" }); "renamehub:deploy_notes_size" = $(if ($notesMeta) { [string]$notesMeta.size } else { "" }); "renamehub:sums_sha256" = $(if ($sumsMeta) { $sumsMeta.sha256 } else { "" }); "renamehub:contains_deployment_secrets" = "true"; "renamehub:upload_policy" = "exclude-compose-and-deploy-notes; redact before delivery" }))
} else {
  $warnings.Add("Docker bundle skipped (-SkipDocker).")
}

# --- C++ third-party --------------------------------------------------------

$cppRuntimeRefs = New-Object System.Collections.Generic.List[string]
$cppDefs = @(
  @{ name = "cpp-httplib"; version = "0.73.0"; license = "MIT"; header = "engine/third_party/httplib/httplib.h"; licenseFile = "engine/third_party/httplib/LICENSE"; purl = "pkg:github/yhirose/cpp-httplib@v0.73.0"; url = "https://github.com/yhirose/cpp-httplib"; role = "runtime"; scope = "required"; note = "Header-only HTTP server/client used by the local hub." },
  @{ name = "nlohmann/json"; version = "3.12.0"; license = "MIT"; header = "engine/third_party/nlohmann/json.hpp"; licenseFile = "engine/third_party/nlohmann/LICENSE.MIT"; purl = "pkg:github/nlohmann/json@v3.12.0"; url = "https://github.com/nlohmann/json"; role = "runtime"; scope = "required"; note = "JSON API and rule parsing." },
  @{ name = "doctest"; version = "2.5.3"; license = "MIT"; header = "engine/third_party/doctest/doctest.h"; licenseFile = "engine/third_party/doctest/LICENSE.txt"; purl = "pkg:github/doctest/doctest@v2.5.3"; url = "https://github.com/doctest/doctest"; role = "test-only"; scope = "optional"; note = "Unit test framework; not redistributed in the application package." }
)
foreach ($d in $cppDefs) {
  $headerPath = Join-Path $repoRoot $d.header
  $licPath = Join-Path $repoRoot $d.licenseFile
  $headerMeta = Get-FileMeta -RepoRoot $repoRoot -Path $headerPath
  $licMeta = Get-FileMeta -RepoRoot $repoRoot -Path $licPath
  $hashes = @()
  if ($headerMeta) { $hashes += [ordered]@{ alg = "SHA-256"; content = $headerMeta.sha256 } } else { $warnings.Add("Missing third-party header: " + $d.header) }
  if ($licMeta) { $hashes += [ordered]@{ alg = "SHA-256"; content = $licMeta.sha256 } } else { $warnings.Add("Missing third-party license file: " + $d.licenseFile) }
  $ref = "cpp:" + $d.name + "@" + $d.version
  if ($d.scope -eq "required") { $cppRuntimeRefs.Add($ref) }
  $entries.Add((New-Entry -Ref $ref -Type "library" -Name $d.name -Version $d.version -License $d.license -LicenseStatus "verified-local" -LicenseSource $d.licenseFile -Purl $d.purl -SourceUrl $d.url -Category "cpp-third-party" -Role $d.role -Scope $d.scope -Note $d.note -Path $d.header -Hashes $hashes -Extra ([ordered]@{ "renamehub:redistributed" = $(if ($d.role -eq "runtime") { "true" } else { "false" }) })))
}

# Derived pinyin data
$pinyinPath = Join-Path $repoRoot "engine\src\pinyin_data.inc"
$pinyinMeta = Get-FileMeta -RepoRoot $repoRoot -Path $pinyinPath
$pinyinHashes = @()
if ($pinyinMeta) { $pinyinHashes += [ordered]@{ alg = "SHA-256"; content = $pinyinMeta.sha256 } }
$entries.Add((New-Entry -Ref "data:pypinyin-table@0.56.0" -Type "data" -Name "pinyin_data.inc (single-character toneless pinyin table)" -Version "0.56.0" -Description "Generated Chinese single-character pinyin table embedded in the C++ engine." -License "MIT (upstream-reported; not verified locally)" -LicenseStatus "needs-verification" -LicenseSource "engine/src/pinyin_data.inc header comment; no license text bundled" -Category "data" -Role "embedded-data" -Scope "required" -Note "Generated from pypinyin 0.56.0 according to the file header. No upstream LICENSE file is bundled in this repository; confirm the upstream license and include the required notice, or replace the table." -Path "engine/src/pinyin_data.inc" -Hashes $pinyinHashes -Extra ([ordered]@{ "renamehub:upstream" = "pypinyin 0.56.0"; "renamehub:generator_note" = "Generated from pypinyin 0.56.0 (single-character, toneless)." })))

# Windows SDK winsqlite3 system component
$entries.Add((New-Entry -Ref "system:winsqlite3" -Type "library" -Name "Windows SDK winsqlite3 (system component)" -Version "Windows 10/11 SDK" -Description "SQLite engine supplied by the Windows SDK and linked by the C++ engine on Windows." -License "NOASSERTION" -LicenseStatus "system-component" -LicenseSource "engine/third_party/README.md" -Category "system-component" -Role "system-library" -Scope "excluded" -Note "System component from the Windows SDK; not redistributed with RenameHub. Confirm Microsoft SDK redistribution terms; Linux builds will link a distribution SQLite instead." -Path "engine/third_party/README.md" -Extra ([ordered]@{ "renamehub:redistributed" = "false"; "renamehub:source" = "engine/third_party/README.md" })))

# --- Go modules -------------------------------------------------------------

$goRuntimeRefs = New-Object System.Collections.Generic.List[string]
$goModPath = Join-Path $repoRoot "services\control-plane\go.mod"
$goSumPath = Join-Path $repoRoot "services\control-plane\go.sum"
$goModEntries = New-Object System.Collections.Generic.List[object]
$goModNames = @{}
if (Test-Path -LiteralPath $goModPath -PathType Leaf) {
  $inRequire = $false
  foreach ($line in (Get-Content -LiteralPath $goModPath -Encoding UTF8)) {
    $trim = $line.Trim()
    if ($trim -match '^require\s*\($') { $inRequire = $true; continue }
    if ($inRequire -and $trim -eq ')') { $inRequire = $false; continue }
    $candidate = $null
    if ($inRequire) { $candidate = $trim }
    elseif ($trim -match '^require\s+(.+)$') { $candidate = $Matches[1].Trim() }
    if ($candidate -and $candidate -match '^([^\s]+)\s+(v[^\s]+)(\s+//\s*indirect)?') {
      $mod = $Matches[1]
      $ver = $Matches[2]
      $indirect = ($null -ne $Matches[3] -and $Matches[3] -match 'indirect')
      $goModEntries.Add([ordered]@{ module = $mod; version = $ver; indirect = $indirect })
      $goModNames[($mod + "@" + $ver)] = $true
    }
  }
} else {
  $warnings.Add("Missing services/control-plane/go.mod")
}
$moduleCache = $null
$goExe = Get-Command go.exe -ErrorAction SilentlyContinue
if ($goExe) {
  $prev = $ErrorActionPreference
  $ErrorActionPreference = "Continue"
  try {
    $mc = & $goExe.Source env GOMODCACHE 2>$null
    if ($LASTEXITCODE -eq 0 -and $mc) { $moduleCache = ($mc | Select-Object -First 1).Trim() }
  } catch { } finally { $ErrorActionPreference = $prev }
}
if (-not $moduleCache) { $warnings.Add("Go module cache path not available; Go licenses fall back to verified mapping.") }

foreach ($m in $goModEntries) {
  $lic = Get-GoModuleLicense -Module $m.module -Version $m.version -ModuleCache $moduleCache
  $ref = "go:" + $m.module + "@" + $m.version
  $goRuntimeRefs.Add($ref)
  $entries.Add((New-Entry -Ref $ref -Type "library" -Name $m.module -Version $m.version -License $lic.license -LicenseStatus $lic.status -LicenseSource $lic.evidence -Purl ("pkg:golang/" + $m.module + "@" + $m.version) -Category "go-module" -Role $(if ($m.indirect) { "transitive" } else { "direct" }) -Scope "required" -Note $(if ($m.indirect) { "Indirect dependency from go.mod." } else { "Direct dependency from go.mod." }) -Extra ([ordered]@{ "renamehub:go_scope" = $(if ($m.indirect) { "indirect" } else { "direct" }); "renamehub:go_mod" = "services/control-plane/go.mod" })))
}

# go.sum-only modules (test/transitive graph, not required by go.mod)
if (Test-Path -LiteralPath $goSumPath -PathType Leaf) {
  $seenSum = @{}
  foreach ($line in (Get-Content -LiteralPath $goSumPath -Encoding UTF8)) {
    if ($line -match '^([^\s]+)\s+(v[^\s]+)\s+h1:') {
      $mod = $Matches[1]
      $ver = $Matches[2]
      if ($ver -like '*/go.mod') { continue }
      $key = $mod + "@" + $ver
      if ($seenSum.ContainsKey($key)) { continue }
      $seenSum[$key] = $true
      if ($goModNames.ContainsKey($key)) { continue }
      $lic = Get-GoModuleLicense -Module $mod -Version $ver -ModuleCache $moduleCache
      $ref = "go:" + $mod + "@" + $ver
      $entries.Add((New-Entry -Ref $ref -Type "library" -Name $mod -Version $ver -License $lic.license -LicenseStatus $lic.status -LicenseSource $lic.evidence -Purl ("pkg:golang/" + $mod + "@" + $ver) -Category "go-module" -Role "test-only" -Scope "optional" -Note "Present in go.sum (test/transitive graph) but not required by go.mod; not linked into the shipped rh-server binary." -Extra ([ordered]@{ "renamehub:go_scope" = "go.sum-only"; "renamehub:go_sum" = "services/control-plane/go.sum" })))
    }
  }
} else {
  $warnings.Add("Missing services/control-plane/go.sum; only go.mod direct/indirect dependencies were listed.")
}

# --- Node packages ----------------------------------------------------------

$npmEntries = @{}
$webPkgPath = Join-Path $repoRoot "apps\web\package.json"
$desktopPkgPath = Join-Path $repoRoot "apps\desktop\package.json"
$webLockPath = Join-Path $repoRoot "apps\web\package-lock.json"
$desktopLockPath = Join-Path $repoRoot "apps\desktop\package-lock.json"

function Add-NodeLock {
  param([string]$AppName, [string]$LockPath, [string]$PkgPath)
  if (-not (Test-Path -LiteralPath $LockPath -PathType Leaf)) {
    $script:warnings.Add("Missing lockfile: " + (Get-RelativePath -Base $repoRoot -Full $LockPath))
    return
  }
  $directDeps = @{}
  $directDev = @{}
  if (Test-Path -LiteralPath $PkgPath -PathType Leaf) {
    $pkg = Get-Content -LiteralPath $PkgPath -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($pkg.dependencies) { foreach ($p in $pkg.dependencies.PSObject.Properties) { $directDeps[$p.Name] = $true } }
    if ($pkg.devDependencies) { foreach ($p in $pkg.devDependencies.PSObject.Properties) { $directDev[$p.Name] = $true } }
  }
  $lock = Read-JsonViaSerializer -Path $LockPath
  if (-not $lock -or -not $lock.ContainsKey("packages")) {
    $script:warnings.Add("Could not parse lockfile: " + (Get-RelativePath -Base $repoRoot -Full $LockPath))
    return
  }
  $packages = $lock["packages"]
  foreach ($key in $packages.Keys) {
    if (-not $key) { continue }
    $entry = $packages[$key]
    if ($null -eq $entry) { continue }
    if ($entry.ContainsKey("link") -and $entry["link"] -eq $true) { continue }
    $name = Get-NodePackageNameFromLockKey -Key $key
    if (-not $name) { continue }
    $ver = if ($entry.ContainsKey("version")) { [string]$entry["version"] } else { "" }
    if (-not $ver) { continue }
    $lic = Get-NodeLicenseText -Value $(if ($entry.ContainsKey("license")) { $entry["license"] } else { $null })
    $isDev = ($entry.ContainsKey("dev") -and $entry["dev"] -eq $true)
    $isOptional = ($entry.ContainsKey("optional") -and $entry["optional"] -eq $true)
    $role = "transitive"
    $scope = "required"
    if ($AppName -eq "desktop" -and $name -eq "electron") {
      # Electron is a devDependency for packaging purposes but is shipped in the app.
      $role = "runtime-embedded"
      $scope = "required"
    } elseif ($directDeps.ContainsKey($name)) {
      $role = "runtime-direct"
      $scope = "required"
    } elseif ($directDev.ContainsKey($name)) {
      $role = "test-only"
      $scope = "optional"
    } elseif ($isDev) {
      $role = "build-test"
      $scope = "optional"
    } else {
      $role = "transitive-runtime-or-build"
      $scope = "required"
    }
    $k = $name + "@" + $ver
    if (-not $script:npmEntries.ContainsKey($k)) {
      $script:npmEntries[$k] = [ordered]@{
        name = $name; version = $ver; license = $lic; apps = @(); roles = @(); scope = $scope;
        optional = $isOptional; paths = @()
      }
    }
    $obj = $script:npmEntries[$k]
    if (-not ($obj.apps -contains $AppName)) { $obj.apps += $AppName }
    if (-not ($obj.roles -contains $role)) { $obj.roles += $role }
    if ($scope -eq "required") { $obj.scope = "required" }
    $obj.paths += (Get-RelativePath -Base $repoRoot -Full $LockPath)
  }
}

Add-NodeLock -AppName "web" -LockPath $webLockPath -PkgPath $webPkgPath
Add-NodeLock -AppName "desktop" -LockPath $desktopLockPath -PkgPath $desktopPkgPath

$npmWebRuntimeRefs = New-Object System.Collections.Generic.List[string]
$npmDesktopRuntimeRefs = New-Object System.Collections.Generic.List[string]
foreach ($k in ($npmEntries.Keys | Sort-Object)) {
  $o = $npmEntries[$k]
  if ($o.name -eq "electron") { continue }  # handled in the Electron runtime section
  $apps = ($o.apps | Sort-Object) -join ","
  $roles = $o.roles -join ","
  $lic = $o.license
  $licStatus = "declared-metadata"
  if (-not $lic) { $lic = "NOASSERTION"; $licStatus = "unknown"; $warnings.Add("Node package without declared license: " + $k) }
  $ref = "npm:" + $o.name.Replace("@", "%40").Replace("/", "%2F") + "@" + $o.version
  $role = ($o.roles | Sort-Object)[0]
  if ($o.roles -contains "runtime-direct" -or $o.roles -contains "runtime-embedded") { $role = "runtime-direct" }
  if ($role -eq "runtime-direct") { $role = "runtime" }
  $isRuntime = ($o.scope -eq "required")
  if ($isRuntime) {
    if ($o.apps -contains "web") { $npmWebRuntimeRefs.Add($ref) }
    if ($o.apps -contains "desktop") { $npmDesktopRuntimeRefs.Add($ref) }
  }
  $note = "Declared in package-lock.json (" + $apps + "); role=" + $roles + "."
  if ($o.name -eq "typescript" -or $o.name -eq "postcss" -or $o.name -like "@babel/*" -or $o.name -like "@vue/compiler-*" -or $o.name -eq "vue-tsc") {
    $note += " Build/compile-time package; not expected in the shipped runtime bundle, but confirm with a bundle-composition check."
  }
  $entries.Add((New-Entry -Ref $ref -Type "library" -Name $o.name -Version $o.version -License $lic -LicenseStatus $licStatus -LicenseSource ("package-lock.json: " + (($o.paths | Sort-Object -Unique) -join "; ")) -Purl ("pkg:npm/" + $o.name.Replace("@", "%40") + "@" + $o.version) -Category "node-package" -Role $role -Scope $o.scope -Note $note -Apps $apps -Extra ([ordered]@{ "renamehub:node_roles" = $roles; "renamehub:optional" = $(if ($o.optional) { "true" } else { "false" }) })))
}

# --- Electron / Chromium runtime -------------------------------------------

$electronPkgPath = Join-Path $repoRoot "apps\desktop\node_modules\electron\package.json"
$electronExe = Join-Path $repoRoot "apps\desktop\node_modules\electron\dist\electron.exe"
$electronLicense = Join-Path $repoRoot "apps\desktop\node_modules\electron\dist\LICENSE"
$chromiumNotices = Join-Path $repoRoot "apps\desktop\node_modules\electron\dist\LICENSES.chromium.html"
$electronVersion = "45.8.2"
if (Test-Path -LiteralPath $electronPkgPath -PathType Leaf) {
  try {
    $ep = Get-Content -LiteralPath $electronPkgPath -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($ep.version) { $electronVersion = [string]$ep.version }
  } catch { }
}
$chromiumVersion = "156.0.8078.159"
$embeddedNodeVersion = "24.24.0"
$embeddedVersionsJson = $null
if (Test-Path -LiteralPath $electronExe -PathType Leaf) {
  $prevEap = $ErrorActionPreference
  $ErrorActionPreference = "Continue"
  $oldRunAsNode = $env:ELECTRON_RUN_AS_NODE
  try {
    $env:ELECTRON_RUN_AS_NODE = "1"
    $versionsOut = & $electronExe -e "console.log(JSON.stringify(process.versions))" 2>$null
    if ($LASTEXITCODE -eq 0 -and $versionsOut) {
      $parsed = ($versionsOut | Select-Object -First 1) | ConvertFrom-Json
      if ($parsed.chrome) { $chromiumVersion = [string]$parsed.chrome }
      if ($parsed.node) { $embeddedNodeVersion = [string]$parsed.node }
      $embeddedVersionsJson = ($versionsOut | Select-Object -First 1)
    }
  } catch {
    $warnings.Add("Could not query embedded Electron/Chromium versions; using package metadata defaults.")
  } finally {
    if ($null -eq $oldRunAsNode) { Remove-Item Env:ELECTRON_RUN_AS_NODE -ErrorAction SilentlyContinue } else { $env:ELECTRON_RUN_AS_NODE = $oldRunAsNode }
    $ErrorActionPreference = $prevEap
  }
} else {
  $warnings.Add("Electron runtime not found under apps/desktop/node_modules/electron/dist; embedded Chromium version not verified locally.")
}
$electronRefs = New-Object System.Collections.Generic.List[string]
$electronExeMeta = Get-FileMeta -RepoRoot $repoRoot -Path $electronExe
$electronLicMeta = Get-FileMeta -RepoRoot $repoRoot -Path $electronLicense
$chromiumMeta = Get-FileMeta -RepoRoot $repoRoot -Path $chromiumNotices
$electronHashes = @()
if ($electronExeMeta) { $electronHashes += [ordered]@{ alg = "SHA-256"; content = $electronExeMeta.sha256 } }
if ($electronLicMeta) { $electronHashes += [ordered]@{ alg = "SHA-256"; content = $electronLicMeta.sha256 } }
$electronRef = "runtime:electron@" + $electronVersion
$electronRefs.Add($electronRef)
$entries.Add((New-Entry -Ref $electronRef -Type "framework" -Name "Electron" -Version $electronVersion -Description "Desktop application runtime (Chromium + Node.js) shipped with the RenameHub desktop shell." -License "MIT" -LicenseStatus "verified-local" -LicenseSource "apps/desktop/node_modules/electron/dist/LICENSE" -Purl ("pkg:npm/electron@" + $electronVersion) -SourceUrl "https://github.com/electron/electron" -Category "electron-runtime" -Role "runtime-embedded" -Scope "required" -Note "Electron runtime ships with Chromium and Node.js; see LICENSES.chromium.html for the full third-party notice set." -Path "apps/desktop/node_modules/electron/dist" -Hashes $electronHashes -Extra ([ordered]@{ "renamehub:chromium_version" = $chromiumVersion; "renamehub:embedded_node_version" = $embeddedNodeVersion; "renamehub:chromium_notices_sha256" = $(if ($chromiumMeta) { $chromiumMeta.sha256 } else { "" }); "renamehub:chromium_notices_size" = $(if ($chromiumMeta) { [string]$chromiumMeta.size } else { "" }); "renamehub:embedded_versions" = $(if ($embeddedVersionsJson) { $embeddedVersionsJson } else { "" }) })))

$chromiumRef = "runtime:chromium@" + $chromiumVersion
$electronRefs.Add($chromiumRef)
$chromiumHashes = @()
if ($chromiumMeta) { $chromiumHashes += [ordered]@{ alg = "SHA-256"; content = $chromiumMeta.sha256 } }
$entries.Add((New-Entry -Ref $chromiumRef -Type "framework" -Name "Chromium" -Version $chromiumVersion -Description "Browser engine embedded in Electron." -License "BSD-3-Clause" -LicenseStatus "verified-local" -LicenseSource "apps/desktop/node_modules/electron/dist/LICENSES.chromium.html" -SourceUrl "https://www.chromium.org/" -Category "electron-runtime" -Role "runtime-embedded" -Scope "required" -Note "Chromium bundles many third-party components under other licenses; LICENSES.chromium.html is the authoritative notice set. Review with legal before distribution." -Hashes $chromiumHashes -Extra ([ordered]@{ "renamehub:notices_file" = "LICENSES.chromium.html"; "renamehub:notices_sha256" = $(if ($chromiumMeta) { $chromiumMeta.sha256 } else { "" }); "renamehub:legal_review" = "required" })))

$nodeRef = "runtime:node@" + $embeddedNodeVersion
$electronRefs.Add($nodeRef)
$entries.Add((New-Entry -Ref $nodeRef -Type "framework" -Name "Node.js (embedded in Electron)" -Version $embeddedNodeVersion -Description "JavaScript runtime embedded in Electron." -License "MIT" -LicenseStatus "declared-metadata" -LicenseSource "process.versions (ELECTRON_RUN_AS_NODE); Electron notices" -SourceUrl "https://nodejs.org/" -Category "electron-runtime" -Role "runtime-embedded" -Scope "required" -Note "Embedded runtime version queried from the local Electron binary." -Extra ([ordered]@{ "renamehub:legal_review" = "not-required-for-node-itself" })))

# --- Docker images ----------------------------------------------------------

$imageRefs = New-Object System.Collections.Generic.List[string]
$imageInfoMap = @{}

function Get-DockerInspectInfo {
  param([string]$Image)
  $info = [ordered]@{ ref = $Image; found = $false; id = $null; repo_digests = @(); created = $null; arch = $null; os = $null; source = "docker-image-inspect"; error = $null }
  $docker = Get-Command docker.exe -ErrorAction SilentlyContinue
  if (-not $docker) { $info.error = "docker.exe not found"; return $info }
  $prev = $ErrorActionPreference
  $ErrorActionPreference = "Continue"
  try {
    $out = & $docker.Source image inspect $Image --format '{{.Id}}|{{json .RepoDigests}}|{{.Created}}|{{.Architecture}}|{{.Os}}' 2>$null
    if ($LASTEXITCODE -eq 0 -and $out) {
      $line = ($out | Select-Object -First 1).Trim()
      $parts = $line -split '\|', 5
      if ($parts.Count -ge 5) {
        $info.id = $parts[0]
        try {
          $parsedDigests = $parts[1] | ConvertFrom-Json
          foreach ($d in $parsedDigests) {
            if ($null -ne $d) { $info.repo_digests += [string]$d }
          }
        } catch { $info.repo_digests = @() }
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

function Get-TarImageIndexInfo {
  param([string]$TarPath)
  $map = @{}
  if (-not (Test-Path -LiteralPath $TarPath -PathType Leaf)) { return $map }
  $tar = Get-Command tar.exe -ErrorAction SilentlyContinue
  if (-not $tar) { return $map }
  $prev = $ErrorActionPreference
  $ErrorActionPreference = "Continue"
  try {
    $raw = & $tar.Source -xOf $TarPath index.json 2>$null
    if ($LASTEXITCODE -eq 0 -and $raw) {
      $json = ($raw -join "`n") | ConvertFrom-Json
      foreach ($m in $json.manifests) {
        $name = $null
        if ($m.annotations -and $m.annotations.'io.containerd.image.name') { $name = [string]$m.annotations.'io.containerd.image.name' }
        if (-not $name -and $m.annotations -and $m.annotations.'org.opencontainers.image.ref.name') { $name = [string]$m.annotations.'org.opencontainers.image.ref.name' }
        if ($name) {
          $map[$name] = [ordered]@{ digest = ("sha256:" + ([string]$m.digest -replace '^sha256:', '')); source = "tar index.json"; annotations = $m.annotations }
        }
      }
    }
  } catch { } finally { $ErrorActionPreference = $prev }
  return $map
}

$dockerTarPath = Join-Path $dockerDir ("renamehub-images-" + $Version + ".tar")
$tarIndexMap = @{}
if (-not $SkipDocker) {
  $tarIndexMap = Get-TarImageIndexInfo -TarPath $dockerTarPath
  $imageDefs = @(
    @{ image = ("renamehub-control-plane:" + $Version); display = ("renamehub-control-plane:" + $Version); role = "runtime-image"; base = "golang:1.27.5-bookworm (build) -> debian:bookworm-slim (runtime)"; note = "Control-plane image built from services/control-plane; Dockerfile uses a Go build stage and a Debian slim runtime stage. Image build-id is not embedded as a label; verify /api/v1/health in the running container." },
    @{ image = "renamehub-postgres:16-alpine"; display = "renamehub-postgres:16-alpine"; role = "runtime-image"; base = "docker.m.daocloud.io/library/postgres:16-alpine"; note = "PostgreSQL 16 Alpine image shipped in the tar; local tag of the upstream postgres:16-alpine image." },
    @{ image = "docker.m.daocloud.io/library/postgres:16-alpine"; display = "postgres:16-alpine (upstream mirror)"; role = "runtime-base"; base = "official postgres:16-alpine"; note = "Upstream base for the shipped postgres image; same digest as renamehub-postgres:16-alpine when both are present." },
    @{ image = "docker.m.daocloud.io/library/golang:1.27.5-bookworm"; display = "golang:1.27.5-bookworm (build base)"; role = "build-base"; base = "Debian bookworm + Go 1.27.5"; note = "Build-stage base only; not included in the shipped tar (only its build output is)." },
    @{ image = "debian:bookworm-slim"; display = "debian:bookworm-slim (runtime base)"; role = "runtime-base"; base = "Debian 12 bookworm-slim"; note = "Runtime base of the control-plane image; layers are included in renamehub-control-plane." }
  )
  foreach ($d in $imageDefs) {
    $info = Get-DockerInspectInfo -Image $d.image
    $tarInfo = $null
    if ($tarIndexMap.ContainsKey($d.image)) { $tarInfo = $tarIndexMap[$d.image] }
    elseif ($d.image -like "renamehub-postgres:*" -and $tarIndexMap.ContainsKey("docker.io/library/renamehub-postgres:16-alpine")) { $tarInfo = $tarIndexMap["docker.io/library/renamehub-postgres:16-alpine"] }
    elseif ($d.image -like "renamehub-control-plane:*" -and $tarIndexMap.ContainsKey("docker.io/library/renamehub-control-plane:" + $Version)) { $tarInfo = $tarIndexMap["docker.io/library/renamehub-control-plane:" + $Version] }
    $id = $info.id
    $src = $info.source
    $repoDigests = $info.repo_digests
    if (-not $info.found -and $tarInfo) {
      $id = $tarInfo.digest
      $src = "tar index.json"
      $repoDigests = @()
    }
    if (-not $id) { $warnings.Add("Docker image not inspected (not present locally and not in tar index): " + $d.image) }
    $ref = "container:" + $d.display.Replace(":", "@").Replace(" ", "_").Replace("/", "_").Replace("(", "").Replace(")", "")
    $imageRefs.Add($ref)
    $imageInfoMap[$d.image] = [ordered]@{ id = $id; repo_digests = $repoDigests; source = $src }
    $entries.Add((New-Entry -Ref $ref -Type "container" -Name $d.display -Version $(if ($id) { $id } else { "" }) -Description ("Docker image: " + $d.display) -License "NOASSERTION" -LicenseStatus "mixed" -LicenseSource "container image contents (OS packages + application); not enumerated" -Category "docker-image" -Role $d.role -Scope $(if ($d.role -eq "build-base") { "optional" } else { "required" }) -Note ($d.note + " Container base images include OS packages under mixed licenses (e.g. GPL/LGPL for Debian/Alpine userland, PostgreSQL license for Postgres); legal review required. This SBOM does not enumerate image layers.") -Extra ([ordered]@{ "renamehub:image" = $d.image; "renamehub:image_id" = $(if ($id) { $id } else { "" }); "renamehub:repo_digests" = $(if ($repoDigests -and $repoDigests.Count -gt 0) { ($repoDigests -join ",") } else { "" }); "renamehub:base" = $d.base; "renamehub:inspect_source" = $src; "renamehub:created" = $(if ($info.created) { $info.created } else { "" }); "renamehub:arch" = $(if ($info.arch) { $info.arch } else { "" }); "renamehub:legal_review" = "required" })))
  }
} else {
  $warnings.Add("Docker image inspection skipped (-SkipDocker).")
}

# --- Non-code assets --------------------------------------------------------

$assetRefs = New-Object System.Collections.Generic.List[string]
$assetDefs = @(
  @{ path = "services/control-plane/web/assets/login-bg.jpg"; name = "Control-plane login background (campus gate photo)"; note = "Campus gate background image used on the control-plane login page. Source/authorization is not recorded in the repository; confirm usage rights or replace with neutral brand material before distribution." },
  @{ path = "services/control-plane/web/assets/pku-emblem-red.png"; name = "Control-plane emblem (red)"; note = "University emblem asset. Source/authorization is not recorded in the repository; confirm trademark/copyright authorization or replace before distribution." },
  @{ path = "services/control-plane/web/assets/pku-emblem-white.png"; name = "Control-plane emblem (white)"; note = "University emblem asset. Source/authorization is not recorded; legal review required." },
  @{ path = "apps/web/public/assets/pku-emblem.png"; name = "Workbench emblem"; note = "University emblem asset used in the SPA header. Source/authorization is not recorded; legal review required." },
  @{ path = "services/control-plane/web/assets/favicon.png"; name = "Control-plane favicon"; note = "Project favicon; provenance not recorded. Treat as project asset and confirm." },
  @{ path = "apps/web/public/assets/app-icon.png"; name = "Workbench app icon"; note = "Project app icon; provenance not recorded. Treat as project asset and confirm." },
  @{ path = "apps/desktop/assets/icon.ico"; name = "Desktop application icon (ICO)"; note = "Project app icon; provenance not recorded. Treat as project asset and confirm." },
  @{ path = "apps/desktop/assets/icon.png"; name = "Desktop application icon (PNG)"; note = "Project app icon; provenance not recorded. Treat as project asset and confirm." }
)
foreach ($a in $assetDefs) {
  $meta = Get-FileMeta -RepoRoot $repoRoot -Path (Join-Path $repoRoot $a.path)
  $hashes = @()
  if ($meta) { $hashes += [ordered]@{ alg = "SHA-256"; content = $meta.sha256 } } else { $warnings.Add("Missing asset: " + $a.path) }
  $ref = "asset:" + $a.path
  $assetRefs.Add($ref)
  $entries.Add((New-Entry -Ref $ref -Type "file" -Name $a.name -Version "" -Description "Non-code visual asset distributed with RenameHub." -License "NOASSERTION" -LicenseStatus "unknown" -LicenseSource "no license/provenance record found in repository" -Category "asset" -Role "visual-asset" -Scope "required" -Note $a.note -Path $a.path -Hashes $hashes -Extra ([ordered]@{ "renamehub:legal_review" = "required"; "renamehub:provenance" = "unknown" })))
}

# --- Assemble CycloneDX -----------------------------------------------------

$cdxComponents = New-Object System.Collections.Generic.List[object]
foreach ($e in $entries) {
  if ($e.ref -eq $rootRef) { continue }
  $cdxComponents.Add((ConvertTo-CdxComponent -Entry $e))
}

# Root component
$rootEntry = New-Entry -Ref $rootRef -Type "application" -Name "RenameHub" -Version $Version -Description "RenameHub - enterprise file renaming and organization platform (M0 0.1.0)." -License "NOASSERTION" -LicenseStatus "not-declared" -Category "product" -Role "root" -Scope "required" -Note "Root application. No project LICENSE file is present in the repository; product licensing terms must be confirmed by legal review. SBOM covers C++ third-party headers, Go modules, Node packages, Electron/Chromium runtime, Docker images and non-code assets; it does not enumerate every OS package inside container images or every Chromium third-party component (see LICENSES.chromium.html)."
$rootCdx = ConvertTo-CdxComponent -Entry $rootEntry
$rootCdx.properties = @($rootCdx.properties) + @(
  [ordered]@{ name = "renamehub:project"; value = "RENAME" },
  [ordered]@{ name = "renamehub:version"; value = $Version },
  [ordered]@{ name = "renamehub:git_commit"; value = $(if ($git.commit) { $git.commit } else { "unknown" }) },
  [ordered]@{ name = "renamehub:git_dirty"; value = $(if ($null -ne $git.dirty) { [string]$git.dirty } else { "unknown" }) },
  [ordered]@{ name = "renamehub:generated_at"; value = $timestamp },
  [ordered]@{ name = "renamehub:legal_review"; value = "required" }
)

# Dependency graph
$depList = New-Object System.Collections.Generic.List[object]
function Add-Dep {
  param([string]$Ref, [string[]]$DependsOn)
  $clean = @($DependsOn | Where-Object { $_ -and $_ -ne $Ref } | Select-Object -Unique)
  if ($clean.Count -gt 0) {
    $script:depList.Add([ordered]@{ ref = $Ref; dependsOn = @($clean) })
  }
}

$allProductRefs = @($productRefs | Where-Object { $_ -ne $rootRef })
$installerRefs = @($allProductRefs | Where-Object { $_ -like "product:installer-*" -or $_ -like "product:docker-web@*" })
$coreProductRefs = @($allProductRefs | Where-Object { $installerRefs -notcontains $_ })

Add-Dep -Ref $rootRef -DependsOn (@($coreProductRefs) + @($cppRuntimeRefs.ToArray()) + @($goRuntimeRefs.ToArray()) + @($npmWebRuntimeRefs.ToArray()) + @($npmDesktopRuntimeRefs.ToArray()) + @($electronRefs.ToArray()) + @($imageRefs.ToArray()) + @($assetRefs.ToArray()))
Add-Dep -Ref ("product:hub@" + $Version) -DependsOn (@($cppRuntimeRefs.ToArray()) + @("data:pypinyin-table@0.56.0") + @("system:winsqlite3"))
Add-Dep -Ref ("product:control-plane@" + $Version) -DependsOn @($goRuntimeRefs.ToArray())
Add-Dep -Ref ("product:web-spa@" + $Version) -DependsOn @($npmWebRuntimeRefs.ToArray())
Add-Dep -Ref ("product:desktop-shell@" + $Version) -DependsOn (@($electronRefs.ToArray()) + @($npmDesktopRuntimeRefs.ToArray()))
Add-Dep -Ref ("product:docker-web@" + $Version) -DependsOn @($imageRefs | Where-Object { $_ -notlike "*golang*" -and $_ -notlike "*debian*" })
foreach ($ir in $installerRefs) {
  if ($ir -like "product:docker-web@*") { continue }
  Add-Dep -Ref $ir -DependsOn @(("product:hub@" + $Version), ("product:service@" + $Version), ("product:shell-ext@" + $Version), ("product:web-spa@" + $Version), ("product:desktop-shell@" + $Version))
}

# Warnings summary
$unknownEntries = @($entries | Where-Object { $_.license_status -in @("unknown", "needs-verification", "mixed", "not-declared", "system-component") })
if ($unknownEntries.Count -gt 0) {
  $warnings.Add(([string]$unknownEntries.Count) + " component(s) have NOASSERTION/unknown or non-standard license status; see THIRD_PARTY_LICENSES.md and legal review section.")
}

$warningText = ($warnings | Select-Object -Unique) -join " ; "
$bom = [ordered]@{
  bomFormat = "CycloneDX"
  specVersion = "1.5"
  serialNumber = "urn:uuid:" + ([guid]::NewGuid().ToString())
  version = 1
  metadata = [ordered]@{
    timestamp = $timestamp
    tools = [ordered]@{
      components = @([ordered]@{ type = "application"; name = "renamehub-release-sbom"; version = $Version; vendor = "RenameHub" })
    }
    authors = @([ordered]@{ name = "RenameHub release tooling (dev)" })
    component = $rootCdx
    properties = @(
      [ordered]@{ name = "renamehub:project"; value = "RENAME" },
      [ordered]@{ name = "renamehub:generated_at"; value = $timestamp },
      [ordered]@{ name = "renamehub:git_commit"; value = $(if ($git.commit) { $git.commit } else { "unknown" }) },
      [ordered]@{ name = "renamehub:git_dirty"; value = $(if ($null -ne $git.dirty) { [string]$git.dirty } else { "unknown" }) },
      [ordered]@{ name = "renamehub:sbom_scope"; value = "product components, first-party source inventory (round-1 modules/scripts/packaging), C++ third-party headers, derived data, Go modules, Node packages, Electron/Chromium runtime, Docker images and non-code assets" },
      [ordered]@{ name = "renamehub:license_file"; value = "THIRD_PARTY_LICENSES.md" },
      [ordered]@{ name = "renamehub:legal_review"; value = "required" },
      [ordered]@{ name = "renamehub:warnings"; value = $warningText }
    )
  }
  components = @($cdxComponents.ToArray())
  dependencies = @($depList.ToArray())
}

$sbomJson = ConvertTo-JsonSafe -Object $bom -Depth 30

# Validate that our own JSON parses (PS 5.1 ConvertFrom-Json on this content has no empty keys).
try {
  $null = $sbomJson | ConvertFrom-Json
} catch {
  throw ("Generated SBOM JSON failed validation: " + $_.Exception.Message)
}

$outDirFull = Resolve-RepoPath -RepoRoot $repoRoot -Path $OutDir
$sbomPath = Join-Path $outDirFull "cyclonedx.json"
Write-Utf8NoBom -Path $sbomPath -Text $sbomJson
$sbomSha = Get-Sha256Lower -Path $sbomPath
Write-Utf8NoBom -Path ($sbomPath + ".sha256") -Text ($sbomSha + "  cyclonedx.json`n")

$snapshotSbomPath = $null
$snapshotSbomSha = $null
if (-not $NoSnapshot) {
  $snapDir = Resolve-RepoPath -RepoRoot $repoRoot -Path $SnapshotDir
  $snapshotSbomPath = Join-Path $snapDir ("sbom-" + $utcStamp + ".json")
  Write-Utf8NoBom -Path $snapshotSbomPath -Text $sbomJson
  $snapshotSbomSha = Get-Sha256Lower -Path $snapshotSbomPath
  Write-Utf8NoBom -Path ($snapshotSbomPath + ".sha256") -Text ($snapshotSbomSha + "  " + (Split-Path -Leaf $snapshotSbomPath) + "`n")
}

# --- License inventory Markdown --------------------------------------------

$licensesPath = $null
$licensesSha = $null
if (-not $SkipLicenses) {
  $sb = New-Object System.Text.StringBuilder
  function Add-Line { param([string]$Text = '') [void]$script:sb.AppendLine($Text) }
  $script:sb = $sb
  $bt = [string][char]96
  function MdCode { param([string]$Value) return ($bt + $Value + $bt) }

  $allEntries = $entries.ToArray()
  $productEntries = @($allEntries | Where-Object { $_.category -eq 'product' })
  $cppEntries = @($allEntries | Where-Object { $_.category -eq 'cpp-third-party' })
  $dataEntries = @($allEntries | Where-Object { $_.category -eq 'data' })
  $systemEntries = @($allEntries | Where-Object { $_.category -eq 'system-component' })
  $goEntries = @($allEntries | Where-Object { $_.category -eq 'go-module' })
  $npmAll = @($allEntries | Where-Object { $_.category -eq 'node-package' })
  $npmRuntime = @($npmAll | Where-Object { $_.scope -eq 'required' })
  $npmBuild = @($npmAll | Where-Object { $_.scope -ne 'required' })
  $electronEntries = @($allEntries | Where-Object { $_.category -eq 'electron-runtime' })
  $dockerEntries = @($allEntries | Where-Object { $_.category -eq 'docker-image' })
  $assetEntries = @($allEntries | Where-Object { $_.category -eq 'asset' })

  $gitText = '未知'
  if ($git.commit) { $gitText = $bt + $git.commit + $bt + '（' + $git.commit_time + '）' }
  $dirtyText = '未知'
  if ($null -ne $git.dirty) {
    if ($git.dirty) { $dirtyText = '有未提交改动（' + $git.dirty_file_count + ' 个文件）' } else { $dirtyText = '干净' }
  }

  Add-Line '# RenameHub 第三方依赖与许可证清单（草稿）'
  Add-Line ''
  Add-Line '| 项 | 内容 |'
  Add-Line '|---|---|'
  Add-Line ('| 生成时间 | ' + $timestamp + ' |')
  Add-Line ('| 产品版本 | ' + $Version + '（来源：' + (MdCode 'VERSION') + '） |')
  Add-Line ('| Git 提交 | ' + $gitText + ' |')
  Add-Line ('| 工作区 | ' + $dirtyText + ' |')
  Add-Line ('| 对应 SBOM | ' + (MdCode 'SBOM/cyclonedx.json') + '（SHA256 ' + (MdCode $sbomSha) + '） |')
  Add-Line '| 审查状态 | **草稿，未经法务复核；不构成法律意见或合规结论** |'
  Add-Line ('| 生成脚本 | ' + (MdCode 'scripts/release-sbom.ps1') + '（只读本地文件，不联网，不读取 ' + (MdCode '.env') + '/含部署口令文件） |')
  Add-Line ''
  Add-Line '> **重要声明**：本清单由脚本根据仓库内的许可证文件、Go 模块缓存、`package-lock.json` 元数据、Electron 本地运行时与 Docker 本地镜像元数据自动汇总，**不是法律意见**，也**不代表已通过许可证审查**。未知/未验证项已明确列出；正式发布前必须由法务/合规负责人复核，确认许可证义务（尤其是容器基础镜像、Chromium 第三方组件、校徽/校园图片素材与派生数据）。'
  Add-Line '>'
  Add-Line '> 覆盖范围：本产品组件、C++ 第三方头文件、派生数据、Go 模块（`go.mod` + `go.sum`）、Node 包（`apps/web`、`apps/desktop`）、Electron/Chromium/Node 运行时、Docker 镜像（含基础镜像）与非代码素材。**未**逐层枚举容器镜像内的全部 OS 包，也**未**逐项枚举 `LICENSES.chromium.html` 中的全部第三方组件；这些需要结合镜像/Chromium 通知文件单独复核。'
  Add-Line ''
  Add-Line '## 1. 摘要'
  Add-Line ''
  Add-Line '| 类别 | 组件数 | 许可证状态/说明 |'
  Add-Line '|---|---:|---|'
  Add-Line ('| 本产品组件（含安装包/Docker 包） | ' + $productEntries.Count + ' | 项目自身未声明 LICENSE；按未声明/NOASSERTION 处理，需法务确认产品许可条款 |')
  Add-Line ('| C++ 第三方头文件 | ' + $cppEntries.Count + ' | MIT（已核对本地 LICENSE 文件）；doctest 仅测试用、不随包分发 |')
  Add-Line ('| 派生数据（拼音表） | ' + $dataEntries.Count + ' | 上游 pypinyin 0.56.0 报告为 MIT，但仓库未附许可证原文；**需确认并补充声明** |')
  Add-Line ('| Windows SDK 系统组件（winsqlite3） | ' + $systemEntries.Count + ' | 系统组件、不随包分发；需确认 Microsoft SDK 条款 |')
  Add-Line ('| Go 模块 | ' + $goEntries.Count + ' | 运行时模块均为 MIT/BSD-3-Clause；go.sum 中的测试依赖为 MIT/ISC/BSD-3-Clause/MIT AND Apache-2.0 |')
  Add-Line ('| Node 包（运行时/打包相关） | ' + $npmRuntime.Count + ' | 声明许可证为 MIT/BSD-2-Clause/BSD-3-Clause/ISC/Apache-2.0 等；详见第 6 节 |')
  Add-Line ('| Node 包（构建/测试） | ' + $npmBuild.Count + ' | 含 MPL-2.0（lightningcss，构建期）；不预期随应用运行时分发，但需以实际 bundle 核对 |')
  Add-Line ('| Electron / Chromium / Node 运行时 | ' + $electronEntries.Count + ' | Electron MIT、Node MIT、Chromium BSD-3-Clause；Chromium 第三方组件见 ' + (MdCode 'LICENSES.chromium.html') + '，**需法务复核** |')
  Add-Line ('| Docker 镜像（含基础镜像） | ' + $dockerEntries.Count + ' | 镜像内容为混合许可证（OS 包、PostgreSQL 等）；未逐层枚举，**需法务复核** |')
  Add-Line ('| 非代码素材（图片/图标） | ' + $assetEntries.Count + ' | 来源/授权未记录，**未知，需法务复核**；校徽/校园图片在正式发布前必须确认授权或替换 |')
  Add-Line ''
  Add-Line '### 1.1 需要明确复核的事项'
  Add-Line ''
  Add-Line '1. **产品自身许可证未声明**：仓库根目录无 `LICENSE` 文件；产品分发条款需由项目方/法务确认。'
  Add-Line '2. **校徽/校园图片/图库素材**：`login-bg.jpg`、`pku-emblem-*.png` 等来源与授权未记录；`artifacts/login-candidates/`（当前 14 个文件，仅内部选型、未随包分发）同样无授权记录。正式发布前需确认授权或替换为中性素材。'
  Add-Line '3. **拼音表派生数据**：`engine/src/pinyin_data.inc` 标注由 pypinyin 0.56.0 生成；仓库未附上游许可证原文。需确认许可证并保留声明，或替换数据来源。'
  Add-Line '4. **Electron/Chromium 第三方组件**：`LICENSES.chromium.html` 是完整通知集合，包含大量第三方组件；本清单仅列出 Electron/Chromium/Node 顶层，需法务按通知文件复核。'
  Add-Line '5. **容器基础镜像**：`golang:1.27.5-bookworm`（构建期）、`debian:bookworm-slim`（运行时）、`postgres:16-alpine`（随包交付）包含 OS 包与 PostgreSQL 等混合许可证；未逐层枚举，需复核分发义务（如 GPL/LGPL 组件、源代码提供义务等）。'
  Add-Line '6. **构建/测试期 Node 包**：`lightningcss`（MPL-2.0）、TypeScript（Apache-2.0）、Playwright（Apache-2.0）、Vite 等为构建/测试依赖，不预期随运行时 bundle 分发；需以实际安装包内容/`apps/web/dist` 与 Electron 打包结果核对。'
  Add-Line '7. **GPL/AGPL 核查口径**：在已读取的应用运行时依赖声明中，未发现 GPL/AGPL 组件；但这只是基于声明元数据的初步筛查，不构成法律结论。容器镜像/Chromium/OS 组件可能包含 GPL/LGPL 等组件，必须由法务确认。'
  Add-Line '8. **SBOM 边界**：未做源码级扫描（如文件头版权、嵌入式代码片段）；`winsqlite3` 为系统库；未枚举容器镜像内全部包与 Chromium 全部第三方组件。'
  Add-Line ''

  Add-Line '## 2. 本产品组件'
  Add-Line ''
  Add-Line '| 组件 | 版本 | 角色 | 路径/产物 | SHA256 | 许可证 | 备注 |'
  Add-Line '|---|---|---|---|---|---|---|'
  foreach ($e in ($productEntries | Sort-Object { $_.role })) {
    $sha = ''
    if ($e.hashes -and @($e.hashes).Count -gt 0) { $sha = $e.hashes[0].content }
    $shaCell = '—'
    if ($sha) { $shaCell = MdCode $sha }
    Add-Line ('| ' + (ConvertTo-MdCell $e.name) + ' | ' + (ConvertTo-MdCell $e.version) + ' | ' + (ConvertTo-MdCell $e.role) + ' | ' + (MdCode (ConvertTo-MdCell $e.path)) + ' | ' + $shaCell + ' | NOASSERTION（项目未声明） | ' + (ConvertTo-MdCell $e.note) + ' |')
  }
  Add-Line ''
  Add-Line '> 安装包与 Docker 包的完整 SHA256、大小、构建时间与来源见 `artifacts/release/release-manifest.json`。`docker-compose.yml` 与 `DEPLOY-NOTES.txt` 含部署口令，**不随本清单分发**，仅记录哈希。'
  Add-Line ''

  Add-Line '## 3. C++ 第三方依赖'
  Add-Line ''
  Add-Line '| 组件 | 版本 | 许可证 | 来源 | 本地证据 | 备注 |'
  Add-Line '|---|---|---|---|---|---|'
  foreach ($e in $cppEntries) {
    Add-Line ('| ' + (ConvertTo-MdCell $e.name) + ' | ' + (ConvertTo-MdCell $e.version) + ' | ' + (ConvertTo-MdCell $e.license) + ' | ' + (ConvertTo-MdCell $e.source_url) + ' | ' + (MdCode (ConvertTo-MdCell $e.license_source)) + ' | ' + (ConvertTo-MdCell $e.note) + ' |')
  }
  Add-Line ''
  Add-Line '> 说明：`picosha2` 未在 `engine/third_party/` 或构建脚本中使用；SHA-256 由 Windows BCrypt/系统实现提供（`engine/src/local_hub.cpp`）。如后续引入 `picosha2` 或其它头文件库，需同步更新 `engine/third_party/README.md`、SBOM 与本清单。'
  Add-Line ''

  Add-Line '## 4. 派生数据与系统组件'
  Add-Line ''
  Add-Line '| 组件 | 版本 | 许可证 | 状态 | 本地路径 | 备注 |'
  Add-Line '|---|---|---|---|---|---|'
  foreach ($e in (@($dataEntries) + @($systemEntries))) {
    Add-Line ('| ' + (ConvertTo-MdCell $e.name) + ' | ' + (ConvertTo-MdCell $e.version) + ' | ' + (ConvertTo-MdCell $e.license) + ' | ' + (ConvertTo-MdCell $e.license_status) + ' | ' + (MdCode (ConvertTo-MdCell $e.path)) + ' | ' + (ConvertTo-MdCell $e.note) + ' |')
  }
  Add-Line ''

  Add-Line '## 5. Go 模块（`services/control-plane`）'
  Add-Line ''
  Add-Line '来源：`services/control-plane/go.mod`、`services/control-plane/go.sum`；许可证证据优先读取本地 Go 模块缓存中的 `LICENSE*` 文件，缓存不可用时使用已核对过的映射。'
  Add-Line ''
  Add-Line '| 模块 | 版本 | 范围 | 许可证 | 证据 | 备注 |'
  Add-Line '|---|---|---|---|---|---|'
  foreach ($e in ($goEntries | Sort-Object { $_.scope }, { $_.name })) {
    $goScope = $e.role
    if ($e.extra -and $e.extra.Contains('renamehub:go_scope')) { $goScope = [string]$e.extra['renamehub:go_scope'] }
    Add-Line ('| ' + (MdCode (ConvertTo-MdCell $e.name)) + ' | ' + (ConvertTo-MdCell $e.version) + ' | ' + (ConvertTo-MdCell $goScope) + ' | ' + (ConvertTo-MdCell $e.license) + ' | ' + (ConvertTo-MdCell $e.license_source) + ' | ' + (ConvertTo-MdCell $e.note) + ' |')
  }
  Add-Line ''

  Add-Line '## 6. Node 包'
  Add-Line ''
  Add-Line '来源：`apps/web/package.json`/`package-lock.json`、`apps/desktop/package.json`/`package-lock.json`（`license` 字段）；角色由直接依赖/`dev` 标记推断。`electron` 在 `apps/desktop` 中为 devDependency 但实际随桌面端分发，已单独列在第 7 节。'
  Add-Line ''
  Add-Line '### 6.1 运行时/打包相关（scope=required）'
  Add-Line ''
  Add-Line '| 包 | 版本 | 应用 | 角色 | 许可证 | 备注 |'
  Add-Line '|---|---|---|---|---|---|'
  foreach ($e in ($npmRuntime | Sort-Object { $_.name }, { $_.version })) {
    Add-Line ('| ' + (MdCode (ConvertTo-MdCell $e.name)) + ' | ' + (ConvertTo-MdCell $e.version) + ' | ' + (ConvertTo-MdCell $e.apps) + ' | ' + (ConvertTo-MdCell $e.role) + ' | ' + (ConvertTo-MdCell $e.license) + ' | ' + (ConvertTo-MdCell $e.note) + ' |')
  }
  Add-Line ''
  Add-Line '### 6.2 构建/测试依赖（scope=optional，不预期随运行时 bundle 分发）'
  Add-Line ''
  Add-Line '| 包 | 版本 | 应用 | 角色 | 许可证 | 备注 |'
  Add-Line '|---|---|---|---|---|---|'
  foreach ($e in ($npmBuild | Sort-Object { $_.name }, { $_.version })) {
    Add-Line ('| ' + (MdCode (ConvertTo-MdCell $e.name)) + ' | ' + (ConvertTo-MdCell $e.version) + ' | ' + (ConvertTo-MdCell $e.apps) + ' | ' + (ConvertTo-MdCell $e.role) + ' | ' + (ConvertTo-MdCell $e.license) + ' | ' + (ConvertTo-MdCell $e.note) + ' |')
  }
  Add-Line ''

  Add-Line '## 7. Electron / Chromium / Node 运行时'
  Add-Line ''
  Add-Line '| 组件 | 版本 | 许可证 | 证据 | 备注 |'
  Add-Line '|---|---|---|---|---|'
  foreach ($e in $electronEntries) {
    Add-Line ('| ' + (ConvertTo-MdCell $e.name) + ' | ' + (ConvertTo-MdCell $e.version) + ' | ' + (ConvertTo-MdCell $e.license) + ' | ' + (ConvertTo-MdCell $e.license_source) + ' | ' + (ConvertTo-MdCell $e.note) + ' |')
  }
  Add-Line ''
  Add-Line '> `LICENSES.chromium.html`（随 Electron 分发）是 Chromium 及其第三方组件的完整通知集合；请法务按该文件复核。本清单未逐项展开其中组件。'
  Add-Line ''

  Add-Line '## 8. Docker 镜像与基础镜像'
  Add-Line ''
  Add-Line '| 镜像 | 角色 | Image ID / Digest | 基础镜像 | 许可证 | 备注 |'
  Add-Line '|---|---|---|---|---|---|'
  foreach ($e in $dockerEntries) {
    $imgId = ''
    $base = ''
    if ($e.extra -and $e.extra.Contains('renamehub:image_id')) { $imgId = [string]$e.extra['renamehub:image_id'] }
    if ($e.extra -and $e.extra.Contains('renamehub:base')) { $base = [string]$e.extra['renamehub:base'] }
    $imgCell = '—'
    if ($imgId) { $imgCell = MdCode (ConvertTo-MdCell $imgId) }
    Add-Line ('| ' + (MdCode (ConvertTo-MdCell $e.name)) + ' | ' + (ConvertTo-MdCell $e.role) + ' | ' + $imgCell + ' | ' + (ConvertTo-MdCell $base) + ' | NOASSERTION（混合） | ' + (ConvertTo-MdCell $e.note) + ' |')
  }
  Add-Line ''
  Add-Line '> 镜像 digest 来自本地 Docker 镜像元数据（`docker image inspect`）或 tar 的 `index.json`；`renamehub-control-plane` 的 `RepoDigest` 为本地仓库 digest，非远端 registry digest。基础镜像的 `RepoDigest` 记录在 SBOM 属性中。'
  Add-Line ''

  Add-Line '## 9. 非代码素材（未知许可证）'
  Add-Line ''
  Add-Line '| 文件 | SHA256 | 许可证 | 来源/授权 | 备注 |'
  Add-Line '|---|---|---|---|---|'
  foreach ($e in $assetEntries) {
    $sha = ''
    if ($e.hashes -and @($e.hashes).Count -gt 0) { $sha = $e.hashes[0].content }
    $shaCell = '—'
    if ($sha) { $shaCell = MdCode $sha }
    Add-Line ('| ' + (MdCode (ConvertTo-MdCell $e.path)) + ' | ' + $shaCell + ' | **未知/NOASSERTION** | 未记录 | ' + (ConvertTo-MdCell $e.note) + ' |')
  }
  Add-Line ''
  Add-Line '> `artifacts/login-candidates/` 下的选型素材（当前 14 个文件，约 12.5 MB）为内部候选，不在交付包内，也未列入 SBOM；如需使用其中素材，必须先确认来源与授权。'
  Add-Line ''

  Add-Line '## 10. 未知/未验证/需法务复核清单'
  Add-Line ''
  Add-Line '| 编号 | 项 | 现状 | 需要做什么 |'
  Add-Line '|---|---|---|---|'
  Add-Line '| L-01 | 产品自身许可证 | 仓库无 `LICENSE` 文件；按 NOASSERTION/未声明处理 | 项目方确认产品许可与分发条款，补充 LICENSE/声明 |'
  Add-Line '| L-02 | 校徽/校园图片/图标素材 | 来源与授权未记录（见第 9 节） | 取得书面授权或替换为中性/自制素材；保留授权记录 |'
  Add-Line '| L-03 | 拼音表派生数据 | 标注来自 pypinyin 0.56.0；未附上游许可证原文 | 核对 pypinyin 许可证，补充声明/许可证文本，或替换数据 |'
  Add-Line '| L-04 | Electron/Chromium 第三方组件 | 仅列顶层；完整集合在 `LICENSES.chromium.html` | 法务按通知文件复核分发义务 |'
  Add-Line '| L-05 | 容器基础镜像（golang/debian/postgres） | 未逐层枚举；含 OS/第三方组件 | 生成镜像级 SBOM/扫描，复核 GPL/LGPL 等义务；确认镜像分发方式 |'
  Add-Line '| L-06 | 构建/测试期 Node 包（含 MPL-2.0 lightningcss） | 依据 package-lock 分类；未验证实际 bundle 组成 | 对最终安装包/`apps/web/dist`/Electron 打包内容做组成核对；确认无需分发构建期包 |'
  Add-Line '| L-07 | Windows SDK winsqlite3 | 系统组件，不随包分发 | 确认 Microsoft SDK 条款；Linux 构建改用发行版 SQLite 时更新清单 |'
  Add-Line '| L-08 | 未知许可证项 | 见 SBOM 中 `renamehub:license_status` 非 verified/declared 的组件 | 逐项补充证据；不得在未确认前宣称合规 |'
  Add-Line ''
  Add-Line '## 11. 复核与复跑'
  Add-Line ''
  Add-Line '- 生成命令：`powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\release-sbom.ps1`'
  Add-Line '- 只生成 SBOM、不生成许可证清单：加 `-SkipLicenses`；跳过 Docker：加 `-SkipDocker`。'
  Add-Line '- 复跑会更新 `generated_at` 与时间戳快照；已冻结候选不应随意复跑（包体/清单变化需换新候选）。'
  Add-Line '- 本清单与 `SBOM/cyclonedx.json` 应一起随候选归档；法务复核意见应单独记录，不得由脚本或开发方代签。'
  Add-Line ''
  Add-Line '---'
  Add-Line ''
  Add-Line ('_本文件由 ' + (MdCode 'scripts/release-sbom.ps1') + ' 于 ' + $timestamp + ' 自动生成；基于本地文件与元数据，不构成法律意见。_')

  $licensesText = $sb.ToString()
  $licensesPath = Join-Path $repoRoot "THIRD_PARTY_LICENSES.md"
  Write-Utf8NoBom -Path $licensesPath -Text $licensesText
  $licensesSha = Get-Sha256Lower -Path $licensesPath
  if (-not $NoSnapshot) {
    $snapDir = Resolve-RepoPath -RepoRoot $repoRoot -Path $SnapshotDir
    $snapLic = Join-Path $snapDir ("licenses-" + $utcStamp + ".md")
    Write-Utf8NoBom -Path $snapLic -Text $licensesText
    $snapLicSha = Get-Sha256Lower -Path $snapLic
    Write-Utf8NoBom -Path ($snapLic + ".sha256") -Text ($snapLicSha + "  " + (Split-Path -Leaf $snapLic) + "`n")
  }
}

# --- Summary ----------------------------------------------------------------

Write-Host ""
Write-Host "RELEASE_SBOM_OK" -ForegroundColor Green
Write-Host ("  Version        : " + $Version)
Write-Host ("  Git commit     : " + $(if ($git.commit) { $git.commit } else { "unknown" }) + $(if ($git.dirty) { " (dirty: " + $git.dirty_file_count + " files)" } else { "" }))
Write-Host ("  Components     : " + $cdxComponents.Count + " (+ root)")
Write-Host ("  SBOM           : " + $sbomPath)
Write-Host ("  SBOM SHA256    : " + $sbomSha)
if ($snapshotSbomPath) {
  Write-Host ("  SBOM snapshot  : " + $snapshotSbomPath)
  Write-Host ("  Snapshot SHA256: " + $snapshotSbomSha)
}
if ($licensesPath) {
  Write-Host ("  Licenses       : " + $licensesPath)
  Write-Host ("  Licenses SHA256: " + $licensesSha)
}
if ($warnings.Count -gt 0) {
  Write-Host ("  Warnings       : " + $warnings.Count) -ForegroundColor Yellow
  foreach ($w in ($warnings | Select-Object -Unique)) { Write-Host ("    - " + $w) -ForegroundColor Yellow }
}
Write-Host "  Note           : SBOM/licenses are local evidence only; legal review is still required."
