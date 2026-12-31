[CmdletBinding()]
param(
  [string]$HubExe = '',
  [int]$Port = 18448,
  [string]$EvidenceDir = '',
  [int]$DelayMs = 400,
  [int]$FileCount = 8,
  [switch]$SkipHub
)

# SAFE-008 Hub-level concurrency smoke for round 3.
#
# Starts an isolated Local Hub (127.0.0.1:<Port>, default 18448) with a
# temporary data dir and RH_TEST_ITEM_DELAY_MS so jobs hold the cross-process
# apply mutex for a few seconds. Two synchronous POST /api/v1/jobs requests for
# the same paths are fired concurrently (one through HttpClient tasks) and a
# preview is issued while the first job is still running:
#   * exactly one apply succeeds and renames each file once;
#   * the second apply waits for the lock, re-plans against the final state and
#     is rejected with 409 plan_blocked (no double rename, no data loss);
#   * the in-flight preview sees a safe partial state (some sources already
#     gone, the rest ready) and never crashes;
#   * undo of the winning job restores every original name and content.
#
# The installed hub on 18420 and the control plane on 18081 are never touched.

$ErrorActionPreference = "Stop"
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$buildBin = Join-Path $repoRoot "build\agents\round3-safety\bin\Release"
$hub = $(if ($HubExe) { [IO.Path]::GetFullPath($HubExe) } else { Join-Path $buildBin "rh-hub.exe" })
$evidence = $(if ($EvidenceDir) { [IO.Path]::GetFullPath($EvidenceDir) } else { Join-Path $repoRoot "build\agents\round3-safety\evidence" })
$webRoot = Join-Path $repoRoot "engine\web"
if (-not (Test-Path -LiteralPath $hub)) { throw "rh-hub.exe not found at $hub" }
New-Item -ItemType Directory -Force -Path $evidence | Out-Null

$runDir = Join-Path ([IO.Path]::GetTempPath()) ("renamehub-v3-conc-" + [guid]::NewGuid().ToString("N").Substring(0, 10))
$dataDir = Join-Path $runDir "data"
$filesDir = Join-Path $runDir "files"
$hubOut = Join-Path $runDir "hub.stdout.log"
$hubErr = Join-Path $runDir "hub.stderr.log"
$hubProcess = $null
$baseUrl = "http://127.0.0.1:$Port"

$result = [ordered]@{
  started_at = (Get-Date).ToString("o")
  port = $Port
  delay_ms = $DelayMs
  file_count = $FileCount
  first_apply = [ordered]@{ status = $null; state = $null; job_id = $null }
  second_apply = [ordered]@{ status = $null; code = $null }
  in_flight_preview = [ordered]@{ status = $null; items = 0; not_found = 0; ready = 0; ok = $false }
  winner_prefix = $null
  renamed_once = $false
  content_intact = $false
  undo_state = $null
  restored = $false
  passed = $false
  error = $null
}

function Quote-Arg([string]$value) {
  if ($value -match '[\s"]') {
    return '"' + ($value -replace '"', '\"') + '"'
  }
  return $value
}

function Send-Json {
  param(
    [string]$Path,
    [string]$Method = "POST",
    [hashtable]$Headers = @{},
    [string]$Body = "{}"
  )
  $bytes = [Text.Encoding]::UTF8.GetBytes($Body)
  return Invoke-RestMethod -Uri ($script:baseUrl + $Path) -Method $Method -Headers $Headers -ContentType "application/json" -Body $bytes -TimeoutSec 120
}

function Send-AsyncJson {
  param(
    [System.Net.Http.HttpClient]$Client,
    [string]$Path,
    [string]$Body
  )
  $content = New-Object System.Net.Http.StringContent($Body, [Text.Encoding]::UTF8, "application/json")
  return $Client.PostAsync($script:baseUrl + $Path, $content)
}

function Read-TaskResponse($Task) {
  $response = $Task.Result
  $text = $response.Content.ReadAsStringAsync().Result
  $parsed = $null
  try { $parsed = $text | ConvertFrom-Json } catch { }
  return [ordered]@{ status = [int]$response.StatusCode; json = $parsed; text = $text }
}

try {
  New-Item -ItemType Directory -Force -Path $dataDir, $filesDir | Out-Null
  $original = @()
  for ($index = 0; $index -lt $FileCount; $index++) {
    $name = ("001-item{0:D2}.txt" -f $index)
    $path = Join-Path $filesDir $name
    Set-Content -LiteralPath $path -Value ("conc-content-" + $index) -Encoding ASCII
    $original += $path
  }

  $env:RH_TEST_ITEM_DELAY_MS = [string]$DelayMs
  try {
    $argLine = (@(
      "--host", "127.0.0.1",
      "--port", [string]$Port,
      "--web-root", $webRoot,
      "--data-dir", $dataDir
    ) | ForEach-Object { Quote-Arg ([string]$_) }) -join " "
    $hubProcess = Start-Process -FilePath $hub -ArgumentList $argLine -PassThru -WindowStyle Hidden `
      -RedirectStandardOutput $hubOut -RedirectStandardError $hubErr
  } finally {
    Remove-Item Env:RH_TEST_ITEM_DELAY_MS -ErrorAction SilentlyContinue
  }

  $ready = $false
  for ($attempt = 0; $attempt -lt 60; $attempt++) {
    try {
      $health = Invoke-RestMethod -Uri ($baseUrl + "/api/v1/health") -TimeoutSec 2
      if ($health.ok) { $ready = $true; break }
    } catch { Start-Sleep -Milliseconds 300 }
  }
  if (-not $ready) { throw "isolated hub did not become ready on $Port" }

  $index = Invoke-WebRequest -Uri ($baseUrl + "/") -UseBasicParsing -TimeoutSec 10
  $tokenMatch = [regex]::Match($index.Content, 'name="rh-token" content="([0-9a-f]+)"')
  if (-not $tokenMatch.Success) { throw "loopback token was not injected into the local page" }
  $headers = @{ "X-RH-Token" = $tokenMatch.Groups[1].Value }

  $body1 = @{
    paths = @($original)
    kind = "file"
    rules = @(@{ type = "add_prefix"; text = "p1-" })
  } | ConvertTo-Json -Depth 5
  $body2 = @{
    paths = @($original)
    kind = "file"
    rules = @(@{ type = "add_prefix"; text = "p2-" })
  } | ConvertTo-Json -Depth 5
  $previewBody = @{
    paths = @($original)
    kind = "file"
    rules = @(@{ type = "add_prefix"; text = "z-" })
  } | ConvertTo-Json -Depth 5

  Add-Type -AssemblyName System.Net.Http
  [System.Net.ServicePointManager]::DefaultConnectionLimit = 16
  $client = New-Object System.Net.Http.HttpClient
  $client.Timeout = [TimeSpan]::FromSeconds(180)
  $client.DefaultRequestHeaders.Add("X-RH-Token", $tokenMatch.Groups[1].Value)

  # Fire the first synchronous apply, let it start working, then preview the
  # same paths while it holds the apply mutex.
  $task1 = Send-AsyncJson -Client $client -Path "/api/v1/jobs" -Body $body1
  Start-Sleep -Milliseconds 600
  $preview = Send-Json -Path "/api/v1/preview" -Body $previewBody -Headers $headers
  $previewItems = @($preview.data.items)
  $notFound = @($previewItems | Where-Object { $_.status -eq "error" -and $_.code -eq "not_found" }).Count
  $readyCount = @($previewItems | Where-Object { $_.status -eq "ready" }).Count
  $result.in_flight_preview = [ordered]@{
    status = 200
    items = $previewItems.Count
    not_found = $notFound
    ready = $readyCount
    ok = [bool]$preview.ok
  }

  # Second synchronous apply for the same paths: blocks on the cross-process
  # mutex, then re-plans against the final state.
  $task2 = Send-AsyncJson -Client $client -Path "/api/v1/jobs" -Body $body2
  $deadline = (Get-Date).AddSeconds(180)
  while (-not ($task1.IsCompleted -and $task2.IsCompleted)) {
    if ((Get-Date) -gt $deadline) { throw "concurrent apply requests did not finish in time" }
    Start-Sleep -Milliseconds 100
  }
  $response1 = Read-TaskResponse $task1
  $response2 = Read-TaskResponse $task2

  $winner = $null
  $loser = $null
  $winnerBody = $null
  $loserBody = $null
  if ($response1.status -eq 200 -and $response1.json -and $response1.json.ok -and $response1.json.data.state -eq "succeeded") {
    $winner = $response1; $loser = $response2; $winnerBody = $body1; $loserBody = $body2
  } elseif ($response2.status -eq 200 -and $response2.json -and $response2.json.ok -and $response2.json.data.state -eq "succeeded") {
    $winner = $response2; $loser = $response1; $winnerBody = $body2; $loserBody = $body1
  }
  $result.first_apply.status = $response1.status
  $result.first_apply.state = $(if ($response1.json) { [string]$response1.json.data.state } else { $null })
  $result.first_apply.job_id = $(if ($response1.json -and $response1.json.data) { [string]$response1.json.data.id } else { $null })
  $result.second_apply.status = $response2.status
  $result.second_apply.code = $(if ($response2.json) { [string]$response2.json.code } else { $null })

  if (-not $winner) { throw "neither concurrent apply succeeded: $($response1.text) / $($response2.text)" }
  $prefix = $(if ($winnerBody -eq $body1) { "p1-" } else { "p2-" })
  $otherPrefix = $(if ($prefix -eq "p1-") { "p2-" } else { "p1-" })
  $result.winner_prefix = $prefix
  $renamedOnce = $true
  $contentIntact = $true
  for ($index = 0; $index -lt $FileCount; $index++) {
    $name = ("001-item{0:D2}.txt" -f $index)
    $renamed = Join-Path $filesDir ($prefix + $name)
    $wrong = Join-Path $filesDir ($otherPrefix + $name)
    if ((Test-Path -LiteralPath (Join-Path $filesDir $name)) -or (Test-Path -LiteralPath $wrong)) { $renamedOnce = $false }
    if (-not (Test-Path -LiteralPath $renamed)) { $renamedOnce = $false }
    elseif ((Get-Content -LiteralPath $renamed -Raw).Trim() -ne ("conc-content-" + $index)) { $contentIntact = $false }
  }
  $result.renamed_once = $renamedOnce
  $result.content_intact = $contentIntact

  $winnerId = [string]$winner.json.data.id
  $detail = Invoke-RestMethod -Uri ($baseUrl + "/api/v1/jobs/" + $winnerId) -Headers $headers -TimeoutSec 30
  $undo = Send-Json -Path ("/api/v1/jobs/" + $winnerId + "/undo") -Headers $headers -Body "{}"
  $result.undo_state = [string]$undo.data.state
  $restored = $true
  for ($index = 0; $index -lt $FileCount; $index++) {
    $name = ("001-item{0:D2}.txt" -f $index)
    $path = Join-Path $filesDir $name
    if (-not (Test-Path -LiteralPath $path)) { $restored = $false; continue }
    if ((Get-Content -LiteralPath $path -Raw).Trim() -ne ("conc-content-" + $index)) { $restored = $false }
    if (Test-Path -LiteralPath (Join-Path $filesDir ($prefix + $name))) { $restored = $false }
  }
  $result.restored = $restored

  $secondBlocked = ($loser.status -eq 409 -and $loser.json -and $loser.json.code -eq "plan_blocked")
  $result.passed =
    ($preview.ok -eq $true) -and
    ($previewItems.Count -eq $FileCount) -and
    ($notFound -ge 1) -and
    ($readyCount -ge 1) -and
    $secondBlocked -and
    $renamedOnce -and $contentIntact -and
    ($detail.data.state -eq "succeeded") -and
    ($detail.data.summary.done -eq $FileCount) -and
    ($result.undo_state -eq "undone") -and $restored
  if (-not $result.passed) {
    throw "hub concurrency assertions failed (preview ok=$($preview.ok) nf=$notFound ready=$readyCount second=$($loser.status)/$($loser.json.code) renamed=$renamedOnce content=$contentIntact undo=$($result.undo_state) restored=$restored)"
  }
  Write-Host "HUB_CONCURRENCY_PASS=yes"
} catch {
  $result.error = $_.Exception.Message
  $result.passed = $false
  Write-Host ("HUB_CONCURRENCY_FAIL=" + $_.Exception.Message)
  if (Test-Path -LiteralPath $hubErr) { Get-Content -LiteralPath $hubErr | ForEach-Object { Write-Host $_ } }
} finally {
  $result.finished_at = (Get-Date).ToString("o")
  if ($hubProcess -and -not $hubProcess.HasExited) {
    Stop-Process -Id $hubProcess.Id -Force -ErrorAction SilentlyContinue
  }
  Start-Sleep -Milliseconds 300
  if (Test-Path -LiteralPath $hubOut) { Copy-Item -LiteralPath $hubOut -Destination (Join-Path $evidence "hub-concurrency.stdout.log") -Force }
  if (Test-Path -LiteralPath $hubErr) { Copy-Item -LiteralPath $hubErr -Destination (Join-Path $evidence "hub-concurrency.stderr.log") -Force }
  if (Test-Path -LiteralPath $runDir) { Remove-Item -LiteralPath $runDir -Recurse -Force -ErrorAction SilentlyContinue }
  $result | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $evidence "hub-concurrency-result.json") -Encoding UTF8
}

if (-not $result.passed) { exit 1 }
