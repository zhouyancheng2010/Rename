#requires -Version 5.1
<#
.SYNOPSIS
  Collect, sanitize and index RenameHub candidate evidence into
  artifacts/release/evidence/<CandidateId>/ and write evidence-index-final.md.

.DESCRIPTION
  Local-only evidence staging helper. It copies deliverable evidence from
  allow-listed artifact directories (test-runs, bench, control-plane, ui,
  install-verification, reviews, ...) plus release artifacts (manifest, SBOM,
  license inventory, known issues) into the candidate evidence directory.

  Safety rules:
    * Never reads .env files or deployment secret files; DEPLOY-NOTES.txt,
      docker-compose*.yml, .env*, *secret*, *token*, *password*, *cookie*,
      *invite*, private keys and similar file names are excluded before reading.
    * Never copies binaries/installers (artifacts/win, docker tar), scripts,
      or artifacts/login-candidates (unlicensed selection assets).
    * Default per-file limit is 25 MiB; larger files are skipped and listed.
    * Text files are scanned for high-risk secrets; matches are SKIPPED (the
      matched content is never printed or copied).
    * Sensitive path/host/user references in text files are redacted into
      copies: repo root -> <REPO_ROOT>, H:\ / H:/ -> <BENCH_ROOT>, machine name
      -> <HOST>, user name -> <USER>. Original and redacted SHA256 are recorded.
      Screenshots/images cannot be content-scanned; they are flagged
      manual_review=true and must be reviewed before upload.
    * Existing destination files are not overwritten unless -Force is given;
      conflicting files are skipped and reported.
    * No network access, no candidate creation, no upload, no signing.

  Outputs:
    artifacts/release/evidence/<CandidateId>/...                    copied evidence
    artifacts/release/evidence/<CandidateId>/evidence-collection.json
    artifacts/release/evidence-index-final.md

.PARAMETER CandidateId
  Candidate directory name (default: C-RENAME-001). This does NOT create a candidate.

.PARAMETER DryRun
  Enumerate, scan and report planned actions without writing anything.

.PARAMETER Force
  Overwrite existing destination files when content differs.

.PARAMETER MaxFileBytes
  Maximum size of a copied file (default 26214400 = 25 MiB).

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\release-evidence.ps1 -DryRun

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\release-evidence.ps1 -CandidateId C-RENAME-001
#>
[CmdletBinding()]
param(
  [string]$CandidateId = "C-RENAME-001",
  [switch]$DryRun,
  [switch]$Force,
  [int64]$MaxFileBytes = 26214400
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

function Get-BytesSha256 {
  param([byte[]]$Bytes)
  $sha = [System.Security.Cryptography.SHA256]::Create()
  try {
    $hash = $sha.ComputeHash($Bytes)
    return (([BitConverter]::ToString($hash)) -replace "-", "").ToLowerInvariant()
  } finally { $sha.Dispose() }
}

function Get-Sha256Lower {
  param([string]$Path)
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $null }
  return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Write-Utf8NoBom {
  param([string]$Path, [string]$Text)
  $dir = Split-Path -Parent $Path
  if ($dir -and -not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
  [IO.File]::WriteAllText($Path, $Text, (New-Object System.Text.UTF8Encoding($false)))
}

function ConvertTo-MdCell {
  param([string]$Text)
  if ($null -eq $Text) { return "" }
  return (($Text -replace "`r?`n", " ").Replace("|", "\|")).Trim()
}

function Get-TextInfo {
  param([string]$Path)
  $bytes = [IO.File]::ReadAllBytes($Path)
  $encoding = "utf8"
  $text = $null
  if ($bytes.Length -ge 2 -and $bytes[0] -eq 0xFF -and $bytes[1] -eq 0xFE) {
    $encoding = "utf16le"
    $text = [Text.Encoding]::Unicode.GetString($bytes, 2, $bytes.Length - 2)
  } elseif ($bytes.Length -ge 2 -and $bytes[0] -eq 0xFE -and $bytes[1] -eq 0xFF) {
    $encoding = "utf16be"
    $text = [Text.Encoding]::BigEndianUnicode.GetString($bytes, 2, $bytes.Length - 2)
  } elseif ($bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB -and $bytes[2] -eq 0xBF) {
    $encoding = "utf8bom"
    $text = [Text.Encoding]::UTF8.GetString($bytes, 3, $bytes.Length - 3)
  } else {
    try {
      $utf8 = New-Object Text.UTF8Encoding($false, $true)
      $text = $utf8.GetString($bytes)
    } catch {
      $encoding = "ansi"
      $text = [Text.Encoding]::Default.GetString($bytes)
    }
  }
  return [ordered]@{ text = $text; encoding = $encoding; bytes = $bytes }
}

function Get-GitInfo {
  param([string]$RepoRoot)
  $info = [ordered]@{ commit = $null; commit_short = $null; commit_time = $null; dirty = $null; dirty_file_count = $null; available = $false }
  $git = Get-Command git.exe -ErrorAction SilentlyContinue
  if (-not $git) { return $info }
  $prev = $ErrorActionPreference
  $ErrorActionPreference = "Continue"
  try {
    $c = & $git.Source -C $RepoRoot rev-parse HEAD 2>$null
    if ($LASTEXITCODE -eq 0 -and $c) { $info.commit = ($c | Select-Object -First 1).Trim(); $info.commit_short = $info.commit.Substring(0, [Math]::Min(7, $info.commit.Length)); $info.available = $true }
    $ct = & $git.Source -C $RepoRoot log -1 --format=%cI 2>$null
    if ($LASTEXITCODE -eq 0 -and $ct) { $info.commit_time = ($ct | Select-Object -First 1).Trim() }
    $st = @(& $git.Source -C $RepoRoot status --porcelain=v1 2>$null | Where-Object { $_ -and $_.Trim().Length -gt 0 })
    if ($LASTEXITCODE -eq 0) { $info.dirty_file_count = $st.Count; $info.dirty = ($st.Count -gt 0) }
  } catch { } finally { $ErrorActionPreference = $prev }
  return $info
}

# ---------------------------------------------------------------------------
# Destination mapping
# ---------------------------------------------------------------------------

function Get-DestinationRelative {
  param([string]$SourceRel)
  $s = $SourceRel.Replace('\', '/')

  if ($s -eq 'artifacts/release/M0-D11-known-issues.md') { return 'M0-D11/M0-D11-known-issues.md' }
  if ($s -eq 'artifacts/release/V1.0-gap-list.md') { return 'M0-D11/V1.0-gap-list.md' }
  if ($s -eq 'artifacts/release/release-manifest.json') { return 'release/release-manifest.json' }
  if ($s -eq 'artifacts/release/release-manifest.sha256') { return 'release/release-manifest.sha256' }
  if ($s -eq 'SBOM/cyclonedx.json') { return 'release/cyclonedx.json' }
  if ($s -eq 'SBOM/cyclonedx.json.sha256') { return 'release/cyclonedx.json.sha256' }
  if ($s -eq 'THIRD_PARTY_LICENSES.md') { return 'release/THIRD_PARTY_LICENSES.md' }
  if ($s -match '^artifacts/release/(sbom-[^/]+\.json(?:\.sha256)?)$') { return ('release/' + $Matches[1]) }
  if ($s -match '^artifacts/release/(licenses-[^/]+\.md(?:\.sha256)?)$') { return ('release/' + $Matches[1]) }

  if ($s -match '^artifacts/release/install-verification/(.+)$') {
    $rest = $Matches[1]
    $parts = $rest -split '/', 2
    if ($parts.Count -eq 1) {
      $name = $parts[0]
      if ($name -like 'nsis-*') { return ('PKG-003/baseline/' + $name) }
      if ($name -like 'msi-*') { return ('PKG-002/baseline/' + $name) }
      return ('PKG-001/baseline/' + $name)
    }
    $run = $parts[0]
    $inner = $parts[1]
    $base = Split-Path -Leaf $inner
    if ($run -match '^final-') {
      if ($base -like 'nsis-*') { return ('PKG-003/' + $run + '/' + $inner) }
      if ($base -like 'msi-*') { return ('PKG-002/' + $run + '/' + $inner) }
      if ($base -like 'shell-*') { return ('CTX-001/' + $run + '/' + $inner) }
      return ('PKG-001/' + $run + '/' + $inner)
    }
    if ($run -match '^\d{8}-\d{6}$') {
      # Upgrade/downgrade runs (summary.md notes "Target package: ... kind=...")
      # are mapped to PKG-002 (MSI) or PKG-003 (NSIS); Collect runs stay under
      # PKG-001/current-state-<run>.
      $runSummary = Join-Path (Get-RepoRoot) ('artifacts\release\install-verification\' + $run + '\summary.md')
      if (Test-Path -LiteralPath $runSummary -PathType Leaf) {
        try {
          $summaryText = Get-Content -LiteralPath $runSummary -Raw -Encoding UTF8
          if ($summaryText -match 'Target package:.*kind=(Msi|Nsis)') {
            $runKind = $Matches[1]
            if ($runKind -eq 'Msi') { return ('PKG-002/upgrade-msi-' + $run + '/' + $inner) }
            if ($runKind -eq 'Nsis') { return ('PKG-003/upgrade-nsis-' + $run + '/' + $inner) }
          }
        } catch { }
      }
      return ('PKG-001/current-state-' + $run + '/' + $inner)
    }
    return ('PKG-001/' + $run + '/' + $inner)
  }

  if ($s -match '^artifacts/release/docker-verification/([^/]+)/(.+)$') {
    return ('WEB-008/docker-verification-' + $Matches[1] + '/' + $Matches[2])
  }
  if ($s -match '^artifacts/release/shell-verification/([^/]+)/(.+)$') {
    return ('CTX-001/shell-verification-' + $Matches[1] + '/' + $Matches[2])
  }
  if ($s -match '^artifacts/release/lan-access-verification/([^/]+)/(.+)$') {
    return ('WEB-007/lan-access-' + $Matches[1] + '/' + $Matches[2])
  }
  if ($s -match '^artifacts/release/portable-verification/([^/]+)/(.+)$') {
    return ('PKG-004/portable-zip-' + $Matches[1] + '/' + $Matches[2])
  }
  if ($s -match '^artifacts/release/signing-verification/([^/]+)/(.+)$') {
    return ('SEC-004/signing-readiness-' + $Matches[1] + '/' + $Matches[2])
  }

  if ($s -match '^artifacts/test-runs/([^/]+)/(.+)$') {
    $run = $Matches[1]
    $inner = $Matches[2]
    $base = Split-Path -Leaf $inner
    if ($base -eq 'ctest.log') { return ('M0-D2/' + $run + '/' + $inner) }
    if ($base -eq 'go-test.log') { return ('M0-D7/' + $run + '/' + $inner) }
    if ($base -eq 'ui-tests.log') { return ('M0-D3/' + $run + '/' + $inner) }
    if ($base -eq 'control-plane-ui.log') { return ('WEB-008/' + $run + '/' + $inner) }
    return ('M0-D2/' + $run + '/' + $inner)
  }

  if ($s -match '^artifacts/bench/(.+)$') {
    $rest = $Matches[1]
    if ($rest -match '^20261230-H-readonly/(.+)$') { return ('PERF-001/' + $Matches[1]) }
    if ($rest -match '^20261230-synthetic/(.+)$') { return ('PERF-EXEC/' + $Matches[1]) }
    if ($rest -match '^(latest-synthetic\..+|run-synthetic\.console\.log)$') { return ('PERF-EXEC/' + $rest) }
    if ($rest -match '^(latest-readonly\..+|run-readonly\.console\.log|latest\.(json|md)|README\.md)$') { return ('PERF-001/' + $rest) }
    return ('PERF-001/' + $rest)
  }

  if ($s -match '^artifacts/control-plane-nas/(.+)$') { return ('WEB-008/control-plane-nas/' + $Matches[1]) }
  if ($s -match '^artifacts/control-plane/(.+)$') { return ('WEB-008/control-plane/' + $Matches[1]) }
  if ($s -match '^artifacts/ui/(.+)$') { return ('WEB-001/ui/' + $Matches[1]) }
  if ($s -match '^artifacts/desktop/(.+)$') { return ('M0-D4/desktop/' + $Matches[1]) }
  if ($s -match '^artifacts/packaged/(.+)$') { return ('M0-D4/packaged/' + $Matches[1]) }
  if ($s -match '^artifacts/smoke-local-hub/(.+)$') { return ('WEB-005/smoke-local-hub/' + $Matches[1]) }
  if ($s -match '^artifacts/rule-smoke/(.+)$') { return ('WEB-005/rule-smoke/' + $Matches[1]) }
  if ($s -match '^artifacts/reviews/(.+)$') { return ('M0-D11/reviews/' + $Matches[1]) }
  return ('_collected/' + $s)
}

function Get-CaseName {
  param([string]$DestinationRel)
  $idx = $DestinationRel.IndexOf('/')
  if ($idx -gt 0) { return $DestinationRel.Substring(0, $idx) }
  return $DestinationRel
}

function Test-LegacyBaseline {
  param([string]$SourceRel)
  $s = $SourceRel.Replace('\', '/')
  if ($s -match '^artifacts/(control-plane-nas|desktop|packaged)/') { return $true }
  if ($s -match '^artifacts/smoke-local-hub/20261228') { return $true }
  if ($s -match '^artifacts/rule-smoke/2026-12-28') { return $true }
  if ($s -eq 'artifacts/release/install-verification/nsis-install.log') { return $true }
  return $false
}

# ---------------------------------------------------------------------------
# Exclusion / scanning
# ---------------------------------------------------------------------------

$script:AllowedExtensions = @(
  ".log", ".txt", ".md", ".json", ".jsonl", ".csv", ".tsv", ".png", ".jpg", ".jpeg",
  ".gif", ".webp", ".bmp", ".svg", ".pdf", ".html", ".htm", ".xml", ".yml", ".yaml",
  ".ini", ".cfg", ".toml", ".sql", ".diff", ".patch", ".sha256"
)
$script:TextExtensions = @(
  ".log", ".txt", ".md", ".json", ".jsonl", ".csv", ".tsv", ".html", ".htm", ".xml",
  ".yml", ".yaml", ".ini", ".cfg", ".toml", ".sql", ".diff", ".patch", ".sha256"
)
$script:ImageExtensions = @(".png", ".jpg", ".jpeg", ".gif", ".webp", ".bmp", ".svg", ".pdf")

function Test-ExcludedSource {
  param([string]$SourceRel, [string]$Name)
  $s = $SourceRel.Replace('\', '/')
  if ($s -match '(^|/)\.env($|\.)') { return 'env_file' }
  if ($Name -match '(?i)^DEPLOY-NOTES') { return 'deployment_secrets' }
  if ($Name -match '(?i)docker-compose') { return 'deployment_secrets' }
  if ($s -match '(?i)(^|/)(secret|secrets|token|cookie|password|passwd|credential|invite|private[-_]?key|id_rsa|id_ed25519)([^/]*)$') { return 'secret_filename' }
  if ($Name -match '(?i)\.(pem|key|pfx|p12|kdbx|env)$') { return 'secret_filename' }
  if ($s -match '(?i)login-candidates') { return 'unlicensed_selection_assets' }
  if ($Name -match '(?i)(^|[^A-Za-z])H[:：]') { return 'sensitive_path_name' }
  $ext = [IO.Path]::GetExtension($Name).ToLowerInvariant()
  if (-not ($script:AllowedExtensions -contains $ext)) { return 'binary_or_script_extension' }
  return $null
}

$script:SecretPatterns = @(
  @{ label = "private_key"; pattern = '-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----' },
  @{ label = "bearer_token"; pattern = '(?i)Bearer\s+[A-Za-z0-9._~+/=-]{16,}' },
  @{ label = "credential_assignment"; pattern = '(?i)(password|passwd|pwd|token|cookie|invite|secret|api[_-]?key|access[_-]?key)\s*[:=]\s*["'']?[A-Za-z0-9+/=_!@#$%^&*.-]{10,}' },
  @{ label = "db_url_password"; pattern = '(?i)(postgres|postgresql)://[^/\s:]+:[^@\s]+@' },
  @{ label = "cloud_key"; pattern = '(AKIA[0-9A-Z]{16}|ghp_[A-Za-z0-9]{20,}|sk-[A-Za-z0-9]{20,})' }
)

function Get-SecretMatch {
  param([string]$Text)
  foreach ($p in $script:SecretPatterns) {
    $m = [regex]::Match($Text, $p.pattern)
    if ($m.Success) {
      if ($p.label -eq "credential_assignment") {
        # Windows Installer verbose logs contain "Password=**********" as a masked
        # placeholder for ServiceInstall; that is not a secret. Ignore values that
        # consist only of masking asterisks.
        $value = ($m.Value -replace '^[^:=]*[:=]\s*["'']?', '')
        if ($value -match '^\*+$') { continue }
      }
      return $p.label
    }
  }
  return $null
}

function Get-AllStringValues {
  param($Object, $List)
  if ($null -eq $Object) { return }
  if ($Object -is [string]) { $List.Add([string]$Object); return }
  if ($Object -is [System.Collections.IDictionary]) {
    foreach ($k in $Object.Keys) { Get-AllStringValues -Object $Object[$k] -List $List }
    return
  }
  if ($Object -is [System.Collections.IEnumerable]) {
    foreach ($x in $Object) { Get-AllStringValues -Object $x -List $List }
    return
  }
  if ($Object -is [psobject]) {
    foreach ($p in $Object.PSObject.Properties) { Get-AllStringValues -Object $p.Value -List $List }
  }
}

# Discover business/sample directory names from the local benchmark JSON so they
# can be replaced with placeholders. This is generic (no hard-coded H: or
# project directory names): any non-ASCII path-like string in artifacts/bench JSON
# and its non-ASCII segments are treated as sensitive.
function Get-BenchSensitiveTokens {
  param([string]$RepoRoot)
  $pathSet = @{}
  $segSet = @{}
  $repoFull = [IO.Path]::GetFullPath($RepoRoot)
  $repoSegs = @{}
  foreach ($seg in ($repoFull -split '[\\/]+')) {
    if ($seg) { $repoSegs[$seg.ToLowerInvariant()] = $true }
  }
  $skip = @{ "h:" = $true; "c:" = $true; "users" = $true; "administrator" = $true; "admini~1" = $true; "temp" = $true; "appdata" = $true; "local" = $true; "program" = $true; "files" = $true; "programdata" = $true; "windows" = $true; "system32" = $true }
  $benchRoot = Join-Path $RepoRoot "artifacts\bench"
  if (Test-Path -LiteralPath $benchRoot -PathType Container) {
    foreach ($f in @(Get-ChildItem -LiteralPath $benchRoot -Recurse -File -Filter "*.json" -ErrorAction SilentlyContinue)) {
      try {
        $j = Get-Content -LiteralPath $f.FullName -Raw -Encoding UTF8 | ConvertFrom-Json
      } catch { continue }
      $strings = New-Object System.Collections.Generic.List[string]
      Get-AllStringValues -Object $j -List $strings
      foreach ($s in $strings) {
        if (-not $s) { continue }
        if ($s -notmatch '[\\/]') { continue }
        if ($s -match '^(GET|POST|http)') { continue }
        if ($s -notmatch '[^\x00-\x7F]') { continue }
        $trim = $s.Trim()
        if ($trim.Length -gt 2 -and $trim.Length -lt 320) { $pathSet[$trim] = $true }
        foreach ($seg in ($trim -split '[\\/]+')) {
          $seg = $seg.Trim()
          if ($seg.Length -lt 2) { continue }
          if ($seg -notmatch '[^\x00-\x7F]') { continue }
          if ($repoSegs.ContainsKey($seg.ToLowerInvariant())) { continue }
          if ($skip.ContainsKey($seg.ToLowerInvariant())) { continue }
          $segSet[$seg] = $true
        }
      }
    }
  }
  return [ordered]@{
    paths = @($pathSet.Keys | Sort-Object { $_.Length } -Descending | Select-Object -First 80)
    segments = @($segSet.Keys | Sort-Object { $_.Length } -Descending | Select-Object -First 80)
  }
}

function Get-RedactionResult {
  param([string]$Text, [string]$RepoRoot, $BenchTokens = $null)
  $result = $Text
  $counts = [ordered]@{}
  $total = 0

  $replacements = New-Object System.Collections.Generic.List[object]
  $repoFull = [IO.Path]::GetFullPath($RepoRoot)
  $replacements.Add(@{ label = "repo_root"; pattern = [regex]::Escape($repoFull); replacement = "<REPO_ROOT>" })
  $repoEscaped = $repoFull.Replace('\', '\\')
  if ($repoEscaped -ne $repoFull) { $replacements.Add(@{ label = "repo_root"; pattern = [regex]::Escape($repoEscaped); replacement = "<REPO_ROOT>" }) }
  $repoSlash = $repoFull.Replace('\', '/')
  if ($repoSlash -ne $repoFull) { $replacements.Add(@{ label = "repo_root"; pattern = [regex]::Escape($repoSlash); replacement = "<REPO_ROOT>" }) }
  $machine = [Environment]::MachineName
  if ($machine -and $machine.Length -ge 3) { $replacements.Add(@{ label = "host"; pattern = ('(?i)' + [regex]::Escape($machine)); replacement = "<HOST>" }) }
  $user = [Environment]::UserName
  if ($user -and $user.Length -ge 3) { $replacements.Add(@{ label = "user"; pattern = ('(?i)' + [regex]::Escape($user)); replacement = "<USER>" }) }
  $replacements.Add(@{ label = "user_home"; pattern = '(?i)C:\\Users\\[^\\\s"'']+'; replacement = '<USER_HOME>' })
  $replacements.Add(@{ label = "user_home"; pattern = '(?i)C:\\\\Users\\\\[^\\\s"'']+'; replacement = '<USER_HOME>' })
  $replacements.Add(@{ label = "user_home"; pattern = '(?i)C:/Users/[^/\s"'']+'; replacement = '<USER_HOME>' })
  if ($BenchTokens) {
    $i = 0
    foreach ($p in @($BenchTokens.paths)) {
      if (-not $p) { continue }
      $i++
      $replacements.Add(@{ label = "sensitive_path"; pattern = [regex]::Escape([string]$p); replacement = ("<SENSITIVE_PATH_" + $i + ">") })
      $escapedPath = ([string]$p).Replace('\', '\\')
      if ($escapedPath -ne [string]$p) {
        $replacements.Add(@{ label = "sensitive_path"; pattern = [regex]::Escape($escapedPath); replacement = ("<SENSITIVE_PATH_" + $i + ">") })
      }
    }
    $i = 0
    foreach ($s in @($BenchTokens.segments)) {
      if (-not $s) { continue }
      $i++
      $replacements.Add(@{ label = "sensitive_segment"; pattern = [regex]::Escape([string]$s); replacement = ("<SENSITIVE_SEGMENT_" + $i + ">") })
    }
  }
  # JSON-escaped paths may be preceded by a unicode escape (e.g. \u0027H:\\),
  # so the H: path patterns intentionally do not require a non-alphanumeric
  # lookbehind. The bare "H:" drive mention keeps the lookbehind so HH:mm times
  # are not touched.
  $replacements.Add(@{ label = "bench_root"; pattern = '(?i)H:\\\\'; replacement = '<BENCH_ROOT>\\' })
  $replacements.Add(@{ label = "bench_root"; pattern = '(?i)H:\\'; replacement = '<BENCH_ROOT>\' })
  $replacements.Add(@{ label = "bench_root"; pattern = '(?i)H:/'; replacement = '<BENCH_ROOT>/' })
  $replacements.Add(@{ label = "bench_drive"; pattern = '(?i)(?<![A-Za-z0-9])H:'; replacement = '<BENCH_DRIVE>:' })

  foreach ($r in $replacements) {
    $matches = [regex]::Matches($result, $r.pattern)
    if ($matches.Count -gt 0) {
      $result = [regex]::Replace($result, $r.pattern, $r.replacement)
      if (-not $counts.Contains($r.label)) { $counts[$r.label] = 0 }
      $counts[$r.label] = $counts[$r.label] + $matches.Count
      $total += $matches.Count
    }
  }
  return [ordered]@{ text = $result; total = $total; counts = $counts }
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

$repoRoot = Get-RepoRoot
$git = Get-GitInfo -RepoRoot $repoRoot
$benchTokens = Get-BenchSensitiveTokens -RepoRoot $repoRoot
$headTime = $null
if ($git.commit_time) { try { $headTime = [DateTimeOffset]::Parse($git.commit_time) } catch { } }
$now = [DateTimeOffset]::Now
$timestamp = $now.ToString("yyyy-MM-ddTHH:mm:ssK")

$targetRoot = Join-Path $repoRoot ("artifacts\release\evidence\" + $CandidateId)
$collectionJsonPath = Join-Path $targetRoot "evidence-collection.json"
$indexPath = Join-Path $repoRoot "artifacts\release\evidence-index-final.md"

$sourceSpecs = @(
  @{ root = "artifacts/test-runs"; group = "test-runs" },
  @{ root = "artifacts/bench"; group = "bench" },
  @{ root = "artifacts/control-plane"; group = "control-plane" },
  @{ root = "artifacts/control-plane-nas"; group = "control-plane-nas" },
  @{ root = "artifacts/ui"; group = "ui" },
  @{ root = "artifacts/desktop"; group = "desktop" },
  @{ root = "artifacts/packaged"; group = "packaged" },
  @{ root = "artifacts/smoke-local-hub"; group = "smoke-local-hub" },
  @{ root = "artifacts/rule-smoke"; group = "rule-smoke" },
  @{ root = "artifacts/release/install-verification"; group = "install-verification" },
  @{ root = "artifacts/release/portable-verification"; group = "portable-verification" },
  @{ root = "artifacts/release/docker-verification"; group = "docker-verification" },
  @{ root = "artifacts/release/shell-verification"; group = "shell-verification" },
  @{ root = "artifacts/release/lan-access-verification"; group = "lan-access-verification" },
  @{ root = "artifacts/release/signing-verification"; group = "signing-verification" },
  @{ root = "artifacts/reviews"; group = "reviews" }
)

# Explicit release artifacts (never acceptance-plan/CHECKLIST/evidence-index; internal only)
$explicitFiles = New-Object System.Collections.Generic.List[object]
$releaseDir = Join-Path $repoRoot "artifacts\release"
function Add-ExplicitFile {
  param([string]$RelPath, [string]$Group)
  $full = Join-Path $repoRoot ($RelPath.Replace('/', '\'))
  if (Test-Path -LiteralPath $full -PathType Leaf) {
    $script:explicitFiles.Add([ordered]@{ source = $RelPath.Replace('\', '/'); group = $Group })
  }
}
Add-ExplicitFile -RelPath "artifacts/release/release-manifest.json" -Group "release"
Add-ExplicitFile -RelPath "artifacts/release/release-manifest.sha256" -Group "release"
Add-ExplicitFile -RelPath "SBOM/cyclonedx.json" -Group "release"
Add-ExplicitFile -RelPath "SBOM/cyclonedx.json.sha256" -Group "release"
Add-ExplicitFile -RelPath "THIRD_PARTY_LICENSES.md" -Group "release"
Add-ExplicitFile -RelPath "artifacts/release/M0-D11-known-issues.md" -Group "M0-D11"
Add-ExplicitFile -RelPath "artifacts/release/V1.0-gap-list.md" -Group "M0-D11"
$latestSbom = Get-ChildItem -LiteralPath $releaseDir -File -Filter "sbom-*.json" -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
if ($latestSbom) {
  Add-ExplicitFile -RelPath (Get-RelativePath -Base $repoRoot -Full $latestSbom.FullName) -Group "release"
  if (Test-Path -LiteralPath ($latestSbom.FullName + ".sha256") -PathType Leaf) {
    Add-ExplicitFile -RelPath ((Get-RelativePath -Base $repoRoot -Full $latestSbom.FullName) + ".sha256") -Group "release"
  }
}
$latestLic = Get-ChildItem -LiteralPath $releaseDir -File -Filter "licenses-*.md" -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
if ($latestLic) {
  Add-ExplicitFile -RelPath (Get-RelativePath -Base $repoRoot -Full $latestLic.FullName) -Group "release"
  if (Test-Path -LiteralPath ($latestLic.FullName + ".sha256") -PathType Leaf) {
    Add-ExplicitFile -RelPath ((Get-RelativePath -Base $repoRoot -Full $latestLic.FullName) + ".sha256") -Group "release"
  }
}

# Enumerate candidates
$candidates = New-Object System.Collections.Generic.List[object]
$seenSource = @{}
foreach ($spec in $sourceSpecs) {
  $rootFull = Join-Path $repoRoot ($spec.root.Replace('/', '\'))
  if (-not (Test-Path -LiteralPath $rootFull -PathType Container)) { continue }
  $files = @(Get-ChildItem -LiteralPath $rootFull -Recurse -File -ErrorAction SilentlyContinue | Sort-Object FullName)
  foreach ($f in $files) {
    $sourceRel = Get-RelativePath -Base $repoRoot -Full $f.FullName
    if ($seenSource.ContainsKey($sourceRel)) { continue }
    $seenSource[$sourceRel] = $true
    $candidates.Add([ordered]@{ source = $sourceRel; group = $spec.group; full = $f.FullName; last_write = $f.LastWriteTime })
  }
}
foreach ($ef in $explicitFiles.ToArray()) {
  if ($seenSource.ContainsKey($ef.source)) { continue }
  $full = Join-Path $repoRoot ($ef.source.Replace('/', '\'))
  if (-not (Test-Path -LiteralPath $full -PathType Leaf)) { continue }
  $seenSource[$ef.source] = $true
  $candidates.Add([ordered]@{ source = $ef.source; group = $ef.group; full = $full; last_write = (Get-Item -LiteralPath $full).LastWriteTime })
}

$planned = New-Object System.Collections.Generic.List[object]
$skipped = New-Object System.Collections.Generic.List[object]
$conflicts = New-Object System.Collections.Generic.List[object]
$copiedCount = 0
$redactedCount = 0
$manualReviewCount = 0
$totalBytes = 0
$destMap = @{}

foreach ($c in ($candidates | Sort-Object { $_.source })) {
  $sourceRel = $c.source
  $name = Split-Path -Leaf $c.full
  $destRel = Get-DestinationRelative -SourceRel $sourceRel
  $caseName = Get-CaseName -DestinationRel $destRel

  $excl = Test-ExcludedSource -SourceRel $sourceRel -Name $name
  if ($excl) {
    $skipped.Add([ordered]@{ source = $sourceRel; reason = $excl; detail = "excluded by filename/path policy" })
    continue
  }
  $fileInfo = Get-Item -LiteralPath $c.full
  if ($fileInfo.Length -gt $MaxFileBytes) {
    $skipped.Add([ordered]@{ source = $sourceRel; reason = "too_large"; detail = ("size=" + $fileInfo.Length + " > MaxFileBytes=" + $MaxFileBytes) })
    continue
  }

  $ext = [IO.Path]::GetExtension($name).ToLowerInvariant()
  $isText = ($script:TextExtensions -contains $ext)
  $isImage = ($script:ImageExtensions -contains $ext)
  # Release artifacts referenced by release-manifest.json (manifest itself, SBOM,
  # license inventory, known issues, gap list) must be copied byte-identically so
  # their SHA256 values continue to match the manifest/SBOM records. They are
  # secret-scanned but not path/host/user-redacted.
  $isReleaseArtifact = ($sourceRel -match '^(artifacts/release/(release-manifest(\.json|\.sha256)|M0-D11-known-issues\.md|V1\.0-gap-list\.md|sbom-[^/]+|licenses-[^/]+)|SBOM/cyclonedx\.json(\.sha256)?|THIRD_PARTY_LICENSES\.md)$')
  $origBytes = [IO.File]::ReadAllBytes($c.full)
  $origSha = Get-BytesSha256 -Bytes $origBytes
  $redacted = $false
  $redactionCounts = $null
  $redactionTotal = 0
  $encodingChanged = $false
  $outBytes = $origBytes
  $outSha = $origSha
  $flags = New-Object System.Collections.Generic.List[string]

  if ($isText) {
    $info = Get-TextInfo -Path $c.full
    $secret = Get-SecretMatch -Text $info.text
    if ($secret) {
      $skipped.Add([ordered]@{ source = $sourceRel; reason = "sensitive_content"; detail = ("matched pattern: " + $secret + " (content not copied or printed)") })
      continue
    }
    if ($isReleaseArtifact) {
      $flags.Add("release-artifact")
    }
    $rr = if ($isReleaseArtifact) { [ordered]@{ text = $info.text; total = 0; counts = [ordered]@{} } } else { Get-RedactionResult -Text $info.text -RepoRoot $repoRoot -BenchTokens $benchTokens }
    if ($rr.total -gt 0) {
      $redacted = $true
      $redactionCounts = $rr.counts
      $redactionTotal = $rr.total
      $outBytes = [Text.Encoding]::UTF8.GetBytes($rr.text)
      $outSha = Get-BytesSha256 -Bytes $outBytes
      if ($info.encoding -eq "utf16le" -or $info.encoding -eq "utf16be" -or $info.encoding -eq "ansi") { $encodingChanged = $true }
      $flags.Add("redacted")
    }
  } elseif ($isImage) {
    $manualReviewCount++
    $flags.Add("manual-review")
  }

  $legacy = Test-LegacyBaseline -SourceRel $sourceRel
  if ($legacy) { $flags.Add("baseline") }
  $predates = $null
  if ($headTime) { $predates = ($c.last_write -lt $headTime.LocalDateTime); if ($predates) { $flags.Add("predates-head") } }

  $destFull = Join-Path $targetRoot ($destRel.Replace('/', '\'))
  $status = "planned"
  if (-not $DryRun) {
    if (Test-Path -LiteralPath $destFull -PathType Leaf) {
      $existingSha = Get-Sha256Lower -Path $destFull
      if ($existingSha -eq $outSha) {
        $status = "already-present"
      } elseif (-not $Force) {
        $conflicts.Add([ordered]@{ source = $sourceRel; destination = $destRel; existing_sha256 = $existingSha; new_sha256 = $outSha; detail = "destination exists with different content; use -Force to overwrite" })
        $skipped.Add([ordered]@{ source = $sourceRel; reason = "destination_conflict"; detail = ("destination exists with different content: " + $destRel) })
        continue
      } else {
        $status = "overwritten"
      }
    }
    $destDir = Split-Path -Parent $destFull
    if ($destDir -and -not (Test-Path -LiteralPath $destDir)) { New-Item -ItemType Directory -Force -Path $destDir | Out-Null }
    [IO.File]::WriteAllBytes($destFull, $outBytes)
    $copiedCount++
  } else {
    $copiedCount++
  }
  if ($redacted) { $redactedCount++ }
  $totalBytes += $outBytes.Length

  $planned.Add([ordered]@{
    source = $sourceRel
    destination = $destRel
    case = $caseName
    group = $c.group
    size = $outBytes.Length
    original_size = $origBytes.Length
    sha256 = $outSha
    original_sha256 = $origSha
    redacted = $redacted
    release_artifact = $isReleaseArtifact
    redactions = $redactionCounts
    redaction_total = $redactionTotal
    encoding_changed = $encodingChanged
    manual_review = $isImage
    legacy_baseline = $legacy
    predates_head = $predates
    flags = @($flags.ToArray())
    status = $status
    modified_at = $c.last_write.ToString("yyyy-MM-ddTHH:mm:ssK")
  })
  $destMap[$destRel] = $true
}

# ---------------------------------------------------------------------------
# Collection JSON + index
# ---------------------------------------------------------------------------

$skippedByReason = @{}
foreach ($s in $skipped) {
  if (-not $skippedByReason.ContainsKey($s.reason)) { $skippedByReason[$s.reason] = 0 }
  $skippedByReason[$s.reason] = $skippedByReason[$s.reason] + 1
}

$collection = [ordered]@{
  schema_version = "1.0"
  candidate_id = $CandidateId
  generated_at = $timestamp
  generated_by = "scripts/release-evidence.ps1"
  git = [ordered]@{ commit = $git.commit; commit_short = $git.commit_short; commit_time = $git.commit_time; dirty = $git.dirty; dirty_file_count = $git.dirty_file_count }
  target = ("artifacts/release/evidence/" + $CandidateId + "/")
  dry_run = [bool]$DryRun
  policy = [ordered]@{
    max_file_bytes = $MaxFileBytes
    allowed_extensions = @($script:AllowedExtensions)
    text_extensions = @($script:TextExtensions)
    image_extensions = @($script:ImageExtensions)
    excluded_names = @(".env*", "DEPLOY-NOTES.txt", "docker-compose*.yml", "*secret*", "*token*", "*password*", "*cookie*", "*invite*", "*.pem", "*.key", "*.pfx", "*.p12", "*.kdbx", "H:*")
    excluded_sources = @("artifacts/win/** (packages; deliver via project channel)", "artifacts/docker-synology/** (contains deployment secrets and large tar; never copied)", "artifacts/login-candidates/** (unlicensed selection assets)", "artifacts/release/acceptance-plan.md, CHECKLIST.md, evidence-index.md (internal planning documents)", "artifacts/release/evidence/** (target itself)")
    redaction_rules = @("repo root -> <REPO_ROOT>", "H:\ or H:/ -> <BENCH_ROOT>", "machine name -> <HOST>", "user name -> <USER>")
    secret_scan = "high-risk secret patterns cause the file to be skipped; matched content is never printed or copied"
    manual_review = "images/screenshots are not content-scanned; manual_review=true"
    overwrite = "existing destination files are kept unless -Force is given; conflicts are reported"
  }
  totals = [ordered]@{
    planned_or_copied = $planned.Count
    redacted = $redactedCount
    manual_review = $manualReviewCount
    skipped = $skipped.Count
    conflicts = $conflicts.Count
    total_bytes = $totalBytes
    skipped_by_reason = $skippedByReason
  }
  entries = @($planned.ToArray())
  skipped = @($skipped.ToArray())
  conflicts = @($conflicts.ToArray())
}

$collectionJson = $collection | ConvertTo-Json -Depth 20
try { $null = $collectionJson | ConvertFrom-Json } catch { throw ("Generated evidence collection JSON failed validation: " + $_.Exception.Message) }

if (-not $DryRun) {
  if (-not (Test-Path -LiteralPath $targetRoot)) { New-Item -ItemType Directory -Force -Path $targetRoot | Out-Null }
  Write-Utf8NoBom -Path $collectionJsonPath -Text $collectionJson
}
$collectionSha = if ($DryRun) { Get-BytesSha256 -Bytes ([Text.Encoding]::UTF8.GetBytes($collectionJson)) } else { Get-Sha256Lower -Path $collectionJsonPath }

# Build index Markdown
$sb = New-Object System.Text.StringBuilder
function Add-Line { param([string]$Text = '') [void]$script:sb.AppendLine($Text) }
$script:sb = $sb
$bt = [string][char]96
function MdCode { param([string]$Value) return ($bt + $Value + $bt) }

$preferredCaseOrder = @("release", "M0-D11", "M0-D2", "M0-D3", "M0-D4", "M0-D7", "PKG-001", "PKG-002", "PKG-003", "PKG-004", "PKG-005", "PKG-006", "PKG-007", "PKG-008", "CTX-001", "CTX-002", "CTX-003", "CTX-004", "CTX-005", "CTX-006", "SVC-001", "SVC-002", "SVC-003", "SVC-004", "SVC-005", "SVC-006", "SVC-007", "WEB-001", "WEB-002", "WEB-003", "WEB-004", "WEB-005", "WEB-006", "WEB-007", "WEB-008", "WEB-009", "PERF-001", "PERF-002", "PERF-003", "PERF-004", "PERF-005", "PERF-EXEC", "SEC-001", "SEC-002", "SEC-003", "SEC-004", "SEC-005", "COMP-001", "_collected")
$caseGroups = @{}
foreach ($e in $planned) {
  if (-not $caseGroups.ContainsKey($e.case)) { $caseGroups[$e.case] = New-Object System.Collections.Generic.List[object] }
  $caseGroups[$e.case].Add($e)
}
$orderedCases = New-Object System.Collections.Generic.List[string]
foreach ($c in $preferredCaseOrder) { if ($caseGroups.ContainsKey($c)) { $orderedCases.Add($c) } }
foreach ($c in ($caseGroups.Keys | Sort-Object)) { if (-not $orderedCases.Contains($c)) { $orderedCases.Add($c) } }

Add-Line '# RenameHub 候选证据索引（最终版 · 本地暂存）'
Add-Line ''
Add-Line '| 项 | 内容 |'
Add-Line '|---|---|'
Add-Line ('| 候选 | ' + (MdCode $CandidateId) + '（**未创建**；本索引仅本地暂存，不代表平台绑定） |')
Add-Line ('| 版本 | 0.1.0（来源 ' + (MdCode 'VERSION') + '） |')
Add-Line ('| 生成时间 | ' + $timestamp + ' |')
Add-Line ('| 基线提交 | ' + $(if ($git.commit) { MdCode $git.commit + '（' + $git.commit_time + '）' } else { '未知' }) + ' |')
Add-Line ('| 工作区 | ' + $(if ($git.dirty) { '不干净（' + $git.dirty_file_count + ' 个变更路径；第 2 轮并行开发进行中）' } elseif ($null -eq $git.dirty) { '未知' } else { '干净' }) + ' |')
Add-Line ('| 暂存目录 | ' + (MdCode ('artifacts/release/evidence/' + $CandidateId + '/')) + ' |')
Add-Line ('| 机读清单 | ' + (MdCode ('artifacts/release/evidence/' + $CandidateId + '/evidence-collection.json')) + '（SHA256 ' + (MdCode $collectionSha) + '） |')
Add-Line ('| 生成脚本 | ' + (MdCode 'scripts/release-evidence.ps1') + '（本地只读源；不联网；不创建候选/不上传/不签字） |')
Add-Line ('| 结论 | **本地证据暂存与索引；未上传平台；未创建候选/工单；未签字。** |')
Add-Line ''
Add-Line '> **重要**：本索引由脚本生成，用于把本地可交付证据按用例归档、脱敏并标记缺口。**不是 AcceptanceHub 验收结论**；`verify/close/sign` 由平台 `qs/admin` 完成。'
Add-Line '> 所有文本证据均经过秘密扫描；命中高风险模式的文件**未复制**。文本中的仓库根路径、`H:` 路径、主机名、用户名已替换为占位符；原始/脱敏后 SHA256 记录在 `evidence-collection.json`。图片/截图无法自动扫描，已标记 `manual-review`，上传前必须人工检查是否含账号/口令/邀请码/真实业务文件名。'
Add-Line '> 本索引包含截至生成时间的本地证据（含 2026-12-30 18:40–20:00 的安装/升级/便携/Docker/签名证据）；部分早期测试/安装/UI/性能证据来自 76432bb 或 d959e8f 旧构建，**不能直接作为最终候选的正式通过证据**。当前包体为二进制 `2b278be` + HEAD `842e0c0`，工作区不干净（第 2 轮并行开发）；最终候选需在干净提交重建后重采。'
Add-Line ''

Add-Line '## 1. 汇总'
Add-Line ''
Add-Line '| 项 | 数量/说明 |'
Add-Line '|---|---|'
Add-Line ('| 纳入文件（计划/已复制） | ' + $planned.Count + ' |')
Add-Line ('| 其中脱敏改写 | ' + $redactedCount + ' |')
Add-Line ('| 其中图片/截图（需人工复核） | ' + $manualReviewCount + ' |')
Add-Line ('| 其中旧基线（legacy baseline） | ' + @($planned | Where-Object { $_.legacy_baseline }).Count + ' |')
Add-Line ('| 其中早于 HEAD | ' + @($planned | Where-Object { $_.predates_head -eq $true }).Count + ' |')
Add-Line ('| 排除/跳过 | ' + $skipped.Count + ' |')
Add-Line ('| 目标冲突（未覆盖） | ' + $conflicts.Count + ' |')
Add-Line ('| 总字节 | ' + $totalBytes + '（' + [math]::Round($totalBytes / 1MB, 2) + ' MiB） |')
Add-Line ('| 模式 | ' + $(if ($DryRun) { '**DryRun（未写入任何文件）**' } else { '实际写入' }) + ' |')
Add-Line ''
Add-Line '### 1.1 跳过原因分布'
Add-Line ''
Add-Line '| 原因 | 数量 | 说明 |'
Add-Line '|---|---:|---|'
$reasonDesc = @{
  env_file = '`.env`/`.env.*` 文件'
  deployment_secrets = '`DEPLOY-NOTES.txt` / `docker-compose*.yml`（含部署口令）'
  secret_filename = '文件名含 secret/token/password/cookie/invite/私钥等'
  unlicensed_selection_assets = '`artifacts/login-candidates/`（未授权选型素材）'
  sensitive_path_name = '文件名含 H: 等敏感路径'
  binary_or_script_extension = '二进制/脚本/非白名单扩展名（包体走交付渠道）'
  too_large = '超过 MaxFileBytes'
  sensitive_content = '文本命中高风险秘密模式（内容未复制/未打印）'
  destination_conflict = '目标已存在且内容不同（未加 -Force）'
}
foreach ($k in ($skippedByReason.Keys | Sort-Object)) {
  $desc = if ($reasonDesc.ContainsKey($k)) { $reasonDesc[$k] } else { '' }
  Add-Line ('| ' + (MdCode $k) + ' | ' + $skippedByReason[$k] + ' | ' + $desc + ' |')
}
Add-Line ''

Add-Line '## 2. 用例/目录明细'
Add-Line ''
foreach ($case in $orderedCases) {
  $items = @($caseGroups[$case].ToArray() | Sort-Object { $_.destination })
  $caseBytes = 0
  foreach ($i in $items) { $caseBytes += $i.size }
  Add-Line ('### ' + $case + '（' + $items.Count + ' 个文件，' + [math]::Round($caseBytes / 1KB, 1) + ' KiB）')
  Add-Line ''
  Add-Line '| 目标文件（相对候选目录） | 来源 | SHA256 | 大小 | 标记 |'
  Add-Line '|---|---|---|---:|---|'
  foreach ($i in $items) {
    $flagText = ''
    if ($i.flags -and @($i.flags).Count -gt 0) { $flagText = ($i.flags -join ', ') }
    if ($i.redaction_total -gt 0) {
      $parts = @()
      foreach ($k in $i.redactions.Keys) { $parts += ($k + '=' + $i.redactions[$k]) }
      $flagText += $(if ($flagText) { '; ' } else { '' }) + 'redactions: ' + ($parts -join ', ')
    }
    if ($i.encoding_changed) { $flagText += $(if ($flagText) { '; ' } else { '' }) + 'encoding-changed' }
    Add-Line ('| ' + (MdCode (ConvertTo-MdCell $i.destination)) + ' | ' + (MdCode (ConvertTo-MdCell $i.source)) + ' | ' + (MdCode $i.sha256) + ' | ' + $i.size + ' | ' + (ConvertTo-MdCell $flagText) + ' |')
  }
  Add-Line ''
}

$emptyCases = @()
foreach ($c in $preferredCaseOrder) {
  if ($c -eq "_collected") { continue }
  if (-not $caseGroups.ContainsKey($c)) { $emptyCases += $c }
}
Add-Line '### 2.1 尚未填充的用例目录'
Add-Line ''
if ($emptyCases.Count -eq 0) {
  Add-Line '所有已定义用例目录均有文件。'
} else {
  Add-Line ('以下用例目录当前为空（' + $emptyCases.Count + ' 个）：' + (($emptyCases | ForEach-Object { '`' + $_ + '`' }) -join '、') + '。')
  Add-Line ''
  Add-Line '> 空目录表示本次未采集到对应证据，**不等于通过**；请按 `M0-D11-known-issues.md` 与 `V1.0-gap-list.md` 补齐或单列未测/未实现。'
}
Add-Line ''

Add-Line '## 3. 未纳入的证据与原因'
Add-Line ''
Add-Line '| 来源/模式 | 处理 | 原因 |'
Add-Line '|---|---|---|'
Add-Line '| `.env`、`.env.*`、根目录 `docker-compose.yml`、`DEPLOY-NOTES.txt`、含密 compose | **不读取、不复制** | 含本机/部署口令；平台红线；`release-manifest.json` 仅记录哈希 |'
Add-Line '| `artifacts/win/*.exe/.msi/.zip/.wixpdb` | 不复制 | 可执行文件/安装包不在平台证据白名单；通过项目交付渠道提供；`wixpdb` 为调试符号 |'
Add-Line '| `artifacts/docker-synology/**`（tar、compose、DEPLOY-NOTES） | 不复制 | tar 约 153 MB 且含镜像；compose/notes 含部署口令；仅 manifest 记录哈希 |'
Add-Line '| `artifacts/login-candidates/**`（14 个文件） | 不复制 | 内部选型素材，未随包分发、无授权记录；不得上传 |'
Add-Line '| `artifacts/release/acceptance-plan.md`、`CHECKLIST.md`、`evidence-index.md` | 不复制 | 内部计划/清单，含本机路径/主机/账号/操作信息；不上传平台 |'
Add-Line '| `artifacts/release/evidence/**`（目标目录自身） | 不复制 | 避免递归/自引用 |'
Add-Line '| 脚本/可执行/二进制扩展名（`.ps1/.mjs/.exe/.dll/.tar/...`） | 跳过 | 平台白名单不收脚本/可执行文件；仅保留日志/JSON/截图/报告 |'
Add-Line '| 超过 `MaxFileBytes` 的文件 | 跳过并记录 | 平台单文件 ≤100MB；默认 25 MiB 上限 |'
Add-Line '| 命中秘密模式的文本文件 | 跳过并记录（不打印内容） | 防止口令/token/Cookie/私钥进入证据 |'
Add-Line '| 目标已存在且内容不同 | 跳过并记录（除非 `-Force`） | 避免覆盖已有/他人证据；冲突需人工确认 |'
Add-Line ''
if ($skipped.Count -gt 0) {
  Add-Line '### 3.1 本次跳过明细（最多列出 80 条）'
  Add-Line ''
  Add-Line '| 来源 | 原因 | 说明 |'
  Add-Line '|---|---|---|'
  foreach ($s in ($skipped | Select-Object -First 80)) {
    Add-Line ('| ' + (MdCode (ConvertTo-MdCell $s.source)) + ' | ' + (MdCode $s.reason) + ' | ' + (ConvertTo-MdCell $s.detail) + ' |')
  }
  if ($skipped.Count -gt 80) { Add-Line ('| … 其余 ' + ($skipped.Count - 80) + ' 条见 `evidence-collection.json` | | |') }
  Add-Line ''
}
if ($conflicts.Count -gt 0) {
  Add-Line '### 3.2 目标冲突（未覆盖）'
  Add-Line ''
  Add-Line '| 来源 | 目标 | 现有 SHA256 | 新 SHA256 |'
  Add-Line '|---|---|---|---|'
  foreach ($c in $conflicts) {
    Add-Line ('| ' + (MdCode (ConvertTo-MdCell $c.source)) + ' | ' + (MdCode (ConvertTo-MdCell $c.destination)) + ' | ' + (MdCode $c.existing_sha256) + ' | ' + (MdCode $c.new_sha256) + ' |')
  }
  Add-Line ''
}

Add-Line '## 4. 脱敏与人工复核说明'
Add-Line ''
Add-Line '- 文本替换规则：仓库根绝对路径 → `<REPO_ROOT>`；`H:\` / `H:/` → `<BENCH_ROOT>\` / `<BENCH_ROOT>/`；其余 `H:` → `<BENCH_DRIVE>:`；`C:\Users\<name>` / `C:/Users/<name>` → `<USER_HOME>`；主机名 → `<HOST>`；用户名 → `<USER>`；从 bench JSON 自动识别的非 ASCII 业务/样本目录路径与目录段 → `<SENSITIVE_PATH_n>` / `<SENSITIVE_SEGMENT_n>`（不写死任何盘符或业务目录名）。替换后的副本与原文件 SHA256 均记录在 `evidence-collection.json`。'
Add-Line '- 若原文为 UTF-16/ANSI 且发生脱敏，脱敏副本统一写为 UTF-8（无 BOM），`encoding_changed=true`。'
Add-Line '- **发布产物按原字节复制（标记 `release-artifact`，不做路径/主机/用户名替换）**：`release/release-manifest.json`、`release-manifest.sha256`、SBOM、许可证清单、`M0-D11` 下的已知问题/缺口清单必须与 manifest 中记录的 SHA256 一致；若脱敏会改变哈希并破坏候选校验。这些文件已做秘密扫描，不含口令/token；但 manifest 含测试观察文本（如 `USER_DISPLAY=Administrator`）、工具链与主机信息，上传前按需评估。'
Add-Line '- 图片/截图（`artifacts/ui`、`artifacts/control-plane`、`artifacts/desktop`、`artifacts/packaged` 等）不做 OCR/内容扫描，全部标记 `manual-review`；上传前必须人工检查是否含账号口令、邀请码、token、Cookie、真实业务文件名/路径。'
Add-Line '- 命中秘密模式的文件被整份跳过；索引只记录文件名与模式名，不记录匹配内容。'
Add-Line '- `evidence-collection.json` 包含完整条目、原始/脱敏哈希、跳过原因与策略，供复核；**不要上传未脱敏的原始文件**。'
Add-Line ''

Add-Line '## 5. 当前证据缺口（未因本脚本而消失）'
Add-Line ''
Add-Line '| 缺口 | 现状 | 需要的动作 |'
Add-Line '|---|---|---|'
Add-Line '| 候选最终提交与干净工作区 | HEAD `842e0c0`；二进制提交 `2b278be`；工作区不干净（第 2 轮并行开发） | 收尾 → 提交 → 确认 `git status` 干净 |'
Add-Line '| 当前候选包体/重建 | 包体 18:11–18:27（二进制 `2b278be` + 当时工作区的 wxs 修复），早于 HEAD `842e0c0` | 从最终提交重建五形态；核对 `/health` commit=HEAD |'
Add-Line '| MSI 卸载/安装稳定性 | MSI 安装/同版本重装/卸载已实测（`initial-uninstall-msi.log` 已归档）；早期两次 1603 为 360 主动防御干扰；NSIS 卸载残留 1 文件复测未复现但未最终证实（F-06） | 干净环境复测并定位 F-06；补 MSI 空目录残留说明 |'
Add-Line '| 干净 Win11 / Win10 22H2 安装/服务/右键/Web | 当前为开发机（NSIS 0.1.0 `2b278be`）；Win10 未测 | 干净环境执行 PKG/COMP/SVC/CTX/WEB 并归档 |'
Add-Line '| 右键 Explorer 菜单/多选/文件夹/背景/稳定性 | 仅注册表/调用日志；无菜单截图/视频 | 按 CTX-001…006 补证 |'
Add-Line '| 500GB 真实执行/撤销、100 万条目、全盘无界遍历 | 仅 `H:` 只读受控采样 + 合成 200/1k/10k | 独立测试卷补测；否则列未测 |'
Add-Line '| 第 1 轮新增代码测试 | 第 1 轮测试已运行但归档不全；第 2 轮新增（sandbox/AI、MSIX、Hub 认证/局域网、i18n/UI 等）未提交/未验证 | 收尾后构建、测试并归档 |'
Add-Line '| 签名/SBOM 法务复核/素材授权 | 未签名（`unsigned-test`）；自签名测试证书流程已验证（非正式签名）；SBOM/许可证草稿；素材无授权记录 | 正式证书签名；法务复核；补 LICENSE/授权 |'
Add-Line '| 平台候选/工单/上传/签字 | 截至 acceptance-plan 12:53：0 候选/0 工单；本脚本未查询平台 | 平台建单；Lead 按角色执行；dev 不签字 |'
Add-Line ''
Add-Line '> 详细失败/未测/未实现项见 `artifacts/release/M0-D11-known-issues.md` 与 `artifacts/release/V1.0-gap-list.md`；本索引不替代它们。'
Add-Line ''

Add-Line '## 6. 上传前检查清单'
Add-Line ''
Add-Line '- [ ] 证据属于当前项目 `RENAME`、当前候选与当前工单/缺口；未复用旧候选/跨目标。'
Add-Line '- [ ] 未包含 `.env`、`DEPLOY-NOTES.txt`、含密 `docker-compose.yml`、口令、token、Cookie、邀请码、私钥、真实客户数据/文件名。'
Add-Line '- [ ] 图片/截图已人工复核；账号/路径/主机名已按需脱敏。'
Add-Line '- [ ] 文件 ≤100MB、类型在白名单；可执行文件/脚本未上传；包体走项目交付渠道。'
Add-Line '- [ ] 日志含命令/时间/环境/版本/构建号/退出码；失败/未测项单列，未写成通过。'
Add-Line '- [ ] 证据哈希与 `evidence-collection.json` 一致；上传后记录平台返回的 `evidence_id`/`sha256`。'
Add-Line '- [ ] 未自行 verify/sign；未创建空候选；未在 rejected 后重复 submit。'
Add-Line ''
Add-Line '## 7. 复跑'
Add-Line ''
Add-Line ('- 预演：' + (MdCode 'powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\release-evidence.ps1 -DryRun') + '（不写任何文件）')
Add-Line ('- 执行：' + (MdCode ('powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\release-evidence.ps1 -CandidateId ' + $CandidateId)))
Add-Line ('- 覆盖冲突：加 ' + (MdCode '-Force') + '（谨慎使用；会覆盖目标目录已有同名文件）。')
Add-Line ('- 建议顺序：' + (MdCode 'release-sbom.ps1') + ' → ' + (MdCode 'release-manifest.ps1') + ' → ' + (MdCode 'release-evidence.ps1') + '；证据索引会记录 manifest/SBOM/许可证/已知问题的哈希。')
Add-Line ''
Add-Line '---'
Add-Line ''
Add-Line ('_本文件由 ' + (MdCode 'scripts/release-evidence.ps1') + ' 于 ' + $timestamp + ' 自动生成；仅本地暂存索引，不构成验收结论。_')

$indexText = $sb.ToString()
if (-not $DryRun) {
  Write-Utf8NoBom -Path $indexPath -Text $indexText
}

# Console summary
Write-Host ""
Write-Host "RELEASE_EVIDENCE_OK" -ForegroundColor Green
Write-Host ("  Candidate      : " + $CandidateId)
Write-Host ("  Mode           : " + $(if ($DryRun) { "DryRun (no files written)" } else { "write" }))
Write-Host ("  Target         : " + $targetRoot)
Write-Host ("  Included       : " + $planned.Count + " files, " + [math]::Round($totalBytes / 1MB, 2) + " MiB")
Write-Host ("  Redacted       : " + $redactedCount + "   Manual-review(images): " + $manualReviewCount)
Write-Host ("  Skipped        : " + $skipped.Count + "   Conflicts: " + $conflicts.Count)
if ($skippedByReason.Count -gt 0) {
  foreach ($k in ($skippedByReason.Keys | Sort-Object)) { Write-Host ("    - " + $k + ": " + $skippedByReason[$k]) }
}
if ($skipped.Count -gt 0) {
  Write-Host ("  Skipped detail :")
  foreach ($s in ($skipped | Select-Object -First 30)) {
    Write-Host ("    - " + $s.source + "  [" + $s.reason + "] " + $s.detail)
  }
  if ($skipped.Count -gt 30) { Write-Host ("    ... " + ($skipped.Count - 30) + " more (see evidence-collection.json)") }
}
if ($redactedCount -gt 0) {
  Write-Host ("  Redacted files :")
  foreach ($e in ($planned | Where-Object { $_.redacted } | Select-Object -First 40)) {
    $parts = @()
    foreach ($k in $e.redactions.Keys) { $parts += ($k + "=" + $e.redactions[$k]) }
    Write-Host ("    - " + $e.source + "  [" + ($parts -join ", ") + "]")
  }
}
Write-Host ("  Collection JSON: " + $(if ($DryRun) { "(dry-run; not written)" } else { $collectionJsonPath }))
Write-Host ("  Index          : " + $(if ($DryRun) { "(dry-run; not written)" } else { $indexPath }))
Write-Host "  Note           : Local evidence staging only; not uploaded; candidate not created; no signing."
