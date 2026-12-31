[CmdletBinding()]
param(
  [string]$BuildDir = '',
  [string]$EvidenceDir = '',
  [int]$SMBPort = 18447,
  [int]$ConcurrencyPort = 18448,
  [switch]$SkipSMB,
  [switch]$SkipHubConcurrency,
  [switch]$SkipCore
)

# Round-3 safety / filesystem / OPS verification orchestrator.
#
# Runs, in order:
#   1. rh_safety_v3_tests.exe  (SAFE-002/003/004, OPS-002/003/004, SAFE-008
#      in-process + CLI-process cases; SMB cases are skipped here because
#      RH_TEST_SMB_UNC is not set)
#   2. rh_safety_tests.exe     (existing SAFE-007 NTFS semantics suite)
#   3. rh_core_tests.exe       (existing core suite; may take a few minutes)
#   4. scripts/test-safety-v3-smb.ps1            (real SMB share + UNC Hub smoke)
#   5. scripts/test-safety-v3-hub-concurrency.ps1 (two concurrent Hub requests)
#
# Evidence (logs + JSON results) goes to build/agents/round3-safety/evidence.
# Only the isolated ports 18447/18448 are used; 18420/18081 are never touched.
# The SMB share is created against a temporary directory and deleted in finally.

$ErrorActionPreference = "Stop"
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$build = $(if ($BuildDir) { [IO.Path]::GetFullPath($BuildDir) } else { Join-Path $repoRoot "build\agents\round3-safety" })
$bin = Join-Path $build "bin\Release"
$evidence = $(if ($EvidenceDir) { [IO.Path]::GetFullPath($EvidenceDir) } else { Join-Path $build "evidence" })
New-Item -ItemType Directory -Force -Path $evidence | Out-Null

$summary = [ordered]@{
  started_at = (Get-Date).ToString("o")
  build_dir = $build
  evidence_dir = $evidence
  steps = [ordered]@{}
  passed = $false
}

function Run-TestExe {
  param([string]$Name, [string]$Exe, [string[]]$Arguments = @())
  $log = Join-Path $evidence ($Name + ".log")
  if (-not (Test-Path -LiteralPath $Exe)) {
    $summary.steps[$Name] = [ordered]@{ ran = $false; exit_code = $null; log = $null; error = "missing executable: $Exe" }
    Write-Host ("STEP " + $Name + " MISSING=" + $Exe)
    return $false
  }
  Remove-Item Env:RH_TEST_SMB_UNC -ErrorAction SilentlyContinue
  $output = & $Exe @Arguments 2>&1 | Out-String
  $code = $LASTEXITCODE
  Set-Content -LiteralPath $log -Value $output -Encoding UTF8
  $summary.steps[$Name] = [ordered]@{ ran = $true; exit_code = $code; log = $log; error = $null }
  Write-Host ("STEP " + $Name + " EXIT=" + $code)
  return ($code -eq 0)
}

$ok = $true
$ok = (Run-TestExe -Name "safety-v3-tests" -Exe (Join-Path $bin "rh_safety_v3_tests.exe")) -and $ok
if (-not $SkipCore) {
  $ok = (Run-TestExe -Name "safety-tests" -Exe (Join-Path $bin "rh_safety_tests.exe")) -and $ok
  $ok = (Run-TestExe -Name "core-tests" -Exe (Join-Path $bin "rh_core_tests.exe")) -and $ok
}

if (-not $SkipSMB) {
  $smbScript = Join-Path $PSScriptRoot "test-safety-v3-smb.ps1"
  $smbOut = & $smbScript -HubExe (Join-Path $bin "rh-hub.exe") -TestExe (Join-Path $bin "rh_safety_v3_tests.exe") -Port $SMBPort -EvidenceDir $evidence 2>&1 | Out-String
  $smbCode = $LASTEXITCODE
  Set-Content -LiteralPath (Join-Path $evidence "smb-script.log") -Value $smbOut -Encoding UTF8
  $summary.steps["smb"] = [ordered]@{ ran = $true; exit_code = $smbCode; log = (Join-Path $evidence "smb-script.log"); error = $null }
  Write-Host ("STEP smb EXIT=" + $smbCode)
  $ok = ($smbCode -eq 0) -and $ok
}

if (-not $SkipHubConcurrency) {
  $concScript = Join-Path $PSScriptRoot "test-safety-v3-hub-concurrency.ps1"
  $concOut = & $concScript -HubExe (Join-Path $bin "rh-hub.exe") -Port $ConcurrencyPort -EvidenceDir $evidence 2>&1 | Out-String
  $concCode = $LASTEXITCODE
  Set-Content -LiteralPath (Join-Path $evidence "hub-concurrency-script.log") -Value $concOut -Encoding UTF8
  $summary.steps["hub-concurrency"] = [ordered]@{ ran = $true; exit_code = $concCode; log = (Join-Path $evidence "hub-concurrency-script.log"); error = $null }
  Write-Host ("STEP hub-concurrency EXIT=" + $concCode)
  $ok = ($concCode -eq 0) -and $ok
}

$summary.finished_at = (Get-Date).ToString("o")
$summary.passed = $ok
$summary | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $evidence "round3-safety-summary.json") -Encoding UTF8
if (-not $ok) { exit 1 }
Write-Host "SAFETY_V3_ALL_PASS=yes"
