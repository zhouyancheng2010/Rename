[CmdletBinding()]
param(
  [string]$HubExe = '',
  [string]$TestExe = '',
  [int]$Port = 18447,
  [string]$EvidenceDir = '',
  [string]$ShareName = '',
  [switch]$SkipHubSmoke
)

# SAFE-007 real SMB/UNC verification for round 3.
#
# Creates a temporary local SMB share that points ONLY at a throw-away
# directory on the system drive, runs the SMB-gated cases of
# rh_safety_v3_tests.exe against \\127.0.0.1\<share>, then starts an isolated
# Local Hub on 127.0.0.1:<Port> (default 18447) with a temporary data dir and
# exercises scan/preview/apply/undo over UNC through the HTTP API.
#
# The share, its backing directory and the hub data dir are always removed in
# finally. The installed hub on 18420 and the control plane on 18081 are never
# touched. Requires an elevated shell (net share).

$ErrorActionPreference = "Stop"
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$buildBin = Join-Path $repoRoot "build\agents\round3-safety\bin\Release"
$hub = $(if ($HubExe) { [IO.Path]::GetFullPath($HubExe) } else { Join-Path $buildBin "rh-hub.exe" })
$tests = $(if ($TestExe) { [IO.Path]::GetFullPath($TestExe) } else { Join-Path $buildBin "rh_safety_v3_tests.exe" })
$evidence = $(if ($EvidenceDir) { [IO.Path]::GetFullPath($EvidenceDir) } else { Join-Path $repoRoot "build\agents\round3-safety\evidence" })
$webRoot = Join-Path $repoRoot "engine\web"
if (-not (Test-Path -LiteralPath $tests)) { throw "rh_safety_v3_tests.exe not found at $tests" }
if (-not (Test-Path -LiteralPath $hub)) { throw "rh-hub.exe not found at $hub" }
New-Item -ItemType Directory -Force -Path $evidence | Out-Null

if (-not $ShareName) {
  $ShareName = "RenameHubR3Smb" + (Get-Random -Minimum 100000 -Maximum 999999)
}
$shareDir = Join-Path ($env:SystemDrive + "\") ("RenameHubR3Smb-" + [guid]::NewGuid().ToString("N").Substring(0, 10))
$hubData = Join-Path ([IO.Path]::GetTempPath()) ("renamehub-v3-smb-hub-" + [guid]::NewGuid().ToString("N").Substring(0, 10))
$hubOut = Join-Path $hubData "hub.stdout.log"
$hubErr = Join-Path $hubData "hub.stderr.log"
$unc = "\\127.0.0.1\$ShareName"
$smokeDir = Join-Path $unc "hub-smoke"
$hubProcess = $null
$shareCreated = $false

$result = [ordered]@{
  started_at = (Get-Date).ToString("o")
  share_name = $ShareName
  share_dir = $shareDir
  unc = $unc
  share_created = $false
  tests_exit_code = $null
  tests_passed = $false
  tests_log = $null
  hub_port = $Port
  hub_smoke_passed = $false
  hub_smoke = [ordered]@{}
  error = $null
}

function Invoke-Json {
  param(
    [string]$Path,
    [string]$Method = "GET",
    [hashtable]$Headers = @{},
    [byte[]]$Body = $null,
    [string]$ContentType = "application/json"
  )
  $parameters = @{
    Uri = $script:baseUrl + $Path
    Method = $Method
    Headers = $Headers
    TimeoutSec = 30
  }
  if ($null -ne $Body) {
    $parameters.Body = $Body
    $parameters.ContentType = $ContentType
  }
  return Invoke-RestMethod @parameters
}

function Quote-Arg([string]$value) {
  if ($value -match '[\s"]') {
    return '"' + ($value -replace '"', '\"') + '"'
  }
  return $value
}

try {
  # --- 1. Temporary SMB share (elevated shell required).
  New-Item -ItemType Directory -Force -Path $shareDir | Out-Null
  $shareOut = & net.exe share "$ShareName=$shareDir" "/grant:Everyone,FULL" 2>&1 | Out-String
  if ($LASTEXITCODE -ne 0) {
    throw "net share failed (elevation required): $($shareOut.Trim())"
  }
  $shareCreated = $true
  $result.share_created = $true
  $probe = Join-Path $unc "probe.txt"
  Set-Content -LiteralPath $probe -Value "smb-probe" -Encoding ASCII
  if ((Get-Content -LiteralPath $probe -Raw).Trim() -ne "smb-probe") {
    throw "UNC share $unc is not readable/writable"
  }
  Remove-Item -LiteralPath $probe -Force

  # --- 2. SMB-gated C++ cases.
  $testsLog = Join-Path $evidence "safety-v3-smb-tests.log"
  $env:RH_TEST_SMB_UNC = $unc
  try {
    $testOutput = & $tests "--test-case=*SMB*" 2>&1 | Out-String
    $result.tests_exit_code = $LASTEXITCODE
  } finally {
    Remove-Item Env:RH_TEST_SMB_UNC -ErrorAction SilentlyContinue
  }
  Set-Content -LiteralPath $testsLog -Value $testOutput -Encoding UTF8
  $result.tests_log = $testsLog
  $result.tests_passed = ($result.tests_exit_code -eq 0)
  Write-Host "SMB_TESTS_EXIT=$($result.tests_exit_code)"

  # --- 3. Isolated hub smoke over UNC (port 18447, temp data dir).
  if (-not $SkipHubSmoke) {
    New-Item -ItemType Directory -Force -Path $hubData, $smokeDir | Out-Null
    $argLine = (@(
      "--host", "127.0.0.1",
      "--port", [string]$Port,
      "--web-root", $webRoot,
      "--data-dir", $hubData
    ) | ForEach-Object { Quote-Arg ([string]$_) }) -join " "
    $hubProcess = Start-Process -FilePath $hub -ArgumentList $argLine -PassThru -WindowStyle Hidden `
      -RedirectStandardOutput $hubOut -RedirectStandardError $hubErr
    $script:baseUrl = "http://127.0.0.1:$Port"

    $ready = $false
    for ($attempt = 0; $attempt -lt 60; $attempt++) {
      try {
        $health = Invoke-RestMethod -Uri ($script:baseUrl + "/api/v1/health") -TimeoutSec 2
        if ($health.ok) { $ready = $true; break }
      } catch { Start-Sleep -Milliseconds 300 }
    }
    if (-not $ready) { throw "isolated hub did not become ready on $Port" }

    $index = Invoke-WebRequest -Uri ($script:baseUrl + "/") -UseBasicParsing -TimeoutSec 10
    $tokenMatch = [regex]::Match($index.Content, 'name="rh-token" content="([0-9a-f]+)"')
    if (-not $tokenMatch.Success) { throw "loopback token was not injected into the local page" }
    $headers = @{ "X-RH-Token" = $tokenMatch.Groups[1].Value }

    # Files on the share.
    $alpha = Join-Path $smokeDir "001-alpha.txt"
    $beta = Join-Path $smokeDir "002-beta.txt"
    $unicode = Join-Path $smokeDir "中文 文件.txt"
    Set-Content -LiteralPath $alpha -Value "alpha-smb" -Encoding ASCII
    Set-Content -LiteralPath $beta -Value "beta-smb" -Encoding ASCII
    Set-Content -LiteralPath $unicode -Value "unicode-smb" -Encoding UTF8

    $scanPath = "/api/v1/fs/scan?path=" + [uri]::EscapeDataString($smokeDir) + "&recursive=1&include_files=1&include_dirs=1&limit=100"
    $scan = Invoke-Json -Path $scanPath -Headers $headers
    $scanCount = @($scan.data.entries).Count

    $body = @{
      paths = @($alpha, $beta, $unicode)
      kind = "file"
      rules = @(@{ type = "strip_prefix"; pattern = "^[0-9]+[-_ ]+" })
      overrides = @{}
    }
    $body.overrides[$unicode] = "中文 改名.txt"
    $bodyJson = $body | ConvertTo-Json -Depth 6
    $bodyBytes = [Text.Encoding]::UTF8.GetBytes($bodyJson)

    $preview = Invoke-Json -Path "/api/v1/preview" -Method "POST" -Headers $headers -Body $bodyBytes
    $job = Invoke-Json -Path "/api/v1/jobs" -Method "POST" -Headers $headers -Body $bodyBytes
    $jobId = [string]$job.data.id
    $renamed = (Test-Path -LiteralPath (Join-Path $smokeDir "alpha.txt")) -and
      (Test-Path -LiteralPath (Join-Path $smokeDir "中文 改名.txt")) -and
      -not (Test-Path -LiteralPath $alpha) -and -not (Test-Path -LiteralPath $unicode)
    $detail = Invoke-Json -Path ("/api/v1/jobs/" + $jobId) -Headers $headers
    $undo = Invoke-Json -Path ("/api/v1/jobs/" + $jobId + "/undo") -Method "POST" -Headers $headers -Body ([Text.Encoding]::UTF8.GetBytes("{}"))
    $restored = (Test-Path -LiteralPath $alpha) -and (Test-Path -LiteralPath $beta) -and
      (Test-Path -LiteralPath $unicode) -and
      -not (Test-Path -LiteralPath (Join-Path $smokeDir "alpha.txt")) -and
      -not (Test-Path -LiteralPath (Join-Path $smokeDir "中文 改名.txt"))

    # Case-only rename over UNC.
    $caseFile = Join-Path $smokeDir "CaseSmoke.txt"
    Set-Content -LiteralPath $caseFile -Value "case-smb" -Encoding ASCII
    $caseBody = @{
      paths = @($caseFile)
      kind = "file"
      rules = @(@{ type = "case"; mode = "lower" })
    } | ConvertTo-Json -Depth 5
    $caseBytes = [Text.Encoding]::UTF8.GetBytes($caseBody)
    $casePreview = Invoke-Json -Path "/api/v1/preview" -Method "POST" -Headers $headers -Body $caseBytes
    $caseJob = Invoke-Json -Path "/api/v1/jobs" -Method "POST" -Headers $headers -Body $caseBytes
    $caseNameAfterApply = (Get-ChildItem -LiteralPath $smokeDir -Filter "casesmoke.txt" | Select-Object -First 1).Name
    $caseUndo = Invoke-Json -Path ("/api/v1/jobs/" + [string]$caseJob.data.id + "/undo") -Method "POST" -Headers $headers -Body ([Text.Encoding]::UTF8.GetBytes("{}"))
    $caseNameAfterUndo = (Get-ChildItem -LiteralPath $smokeDir -Filter "CaseSmoke.txt" | Select-Object -First 1).Name

    $result.hub_smoke = [ordered]@{
      scan_entries = $scanCount
      preview_ready = $preview.data.summary.ready
      apply_state = [string]$job.data.state
      renamed = $renamed
      job_items = @($detail.data.items).Count
      undo_state = [string]$undo.data.state
      restored = $restored
      case_preview_code = [string]$casePreview.data.items[0].code
      case_apply_state = [string]$caseJob.data.state
      case_name_after_apply = $caseNameAfterApply
      case_undo_state = [string]$caseUndo.data.state
      case_name_after_undo = $caseNameAfterUndo
    }
    $result.hub_smoke_passed =
      ($scanCount -ge 3) -and
      ($preview.data.summary.ready -eq 3) -and
      ($job.data.state -eq "succeeded") -and $renamed -and
      (@($detail.data.items).Count -eq 3) -and
      ($undo.data.state -eq "undone") -and $restored -and
      ($casePreview.data.items[0].code -eq "case_only_rename") -and
      ($caseJob.data.state -eq "succeeded") -and
      ($caseNameAfterApply -eq "casesmoke.txt") -and
      ($caseUndo.data.state -eq "undone") -and
      ($caseNameAfterUndo -eq "CaseSmoke.txt")
    if (-not $result.hub_smoke_passed) { throw "SMB hub smoke assertions failed" }
    Write-Host "SMB_HUB_SMOKE_PASS=yes"
  }

  $result.passed = $result.tests_passed -and ($SkipHubSmoke -or $result.hub_smoke_passed)
} catch {
  $result.error = $_.Exception.Message
  $result.passed = $false
  Write-Host ("SMB_SCRIPT_FAIL=" + $_.Exception.Message)
  if (Test-Path -LiteralPath $hubErr) { Get-Content -LiteralPath $hubErr | ForEach-Object { Write-Host $_ } }
} finally {
  $result.finished_at = (Get-Date).ToString("o")
  if ($hubProcess -and -not $hubProcess.HasExited) {
    Stop-Process -Id $hubProcess.Id -Force -ErrorAction SilentlyContinue
  }
  Start-Sleep -Milliseconds 300
  if (Test-Path -LiteralPath $hubOut) { Copy-Item -LiteralPath $hubOut -Destination (Join-Path $evidence "smb-hub.stdout.log") -Force }
  if (Test-Path -LiteralPath $hubErr) { Copy-Item -LiteralPath $hubErr -Destination (Join-Path $evidence "smb-hub.stderr.log") -Force }
  if ($shareCreated) {
    & net.exe share $ShareName /delete /y 2>&1 | Out-Null
  }
  if (Test-Path -LiteralPath $shareDir) {
    Remove-Item -LiteralPath $shareDir -Recurse -Force -ErrorAction SilentlyContinue
  }
  if (Test-Path -LiteralPath $hubData) {
    Remove-Item -LiteralPath $hubData -Recurse -Force -ErrorAction SilentlyContinue
  }
  $result | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $evidence "smb-result.json") -Encoding UTF8
}

if (-not $result.passed) { exit 1 }
Write-Host "SMB_SCRIPT_PASS=yes"
