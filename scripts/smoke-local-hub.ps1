[CmdletBinding()]
param(
  [int]$Port = 18420,
  [int]$LanPort = 18439,
  [switch]$Lan,
  [string]$HubExe = '',
  [string]$WebRoot = ''
)

$ErrorActionPreference = "Stop"
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$exe = $(if ($HubExe) { [IO.Path]::GetFullPath($HubExe) } else { Join-Path $repoRoot "build\bin\Release\rh-hub.exe" })
$webRoot = $(if ($WebRoot) { [IO.Path]::GetFullPath($WebRoot) } else { Join-Path $repoRoot "engine\web" })
if (-not (Test-Path -LiteralPath $exe)) {
  throw "rh-hub.exe not found at $exe; build the C++ targets first"
}

function Quote-Arg([string]$value) {
  if ($value -match '[\s"]') {
    return '"' + ($value -replace '"', '\"') + '"'
  }
  return $value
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

function Get-LanIPv4 {
  $candidates = @()
  foreach ($nic in [System.Net.NetworkInformation.NetworkInterface]::GetAllNetworkInterfaces()) {
    if ($nic.OperationalStatus -ne [System.Net.NetworkInformation.OperationalStatus]::Up) { continue }
    foreach ($unicast in $nic.GetIPProperties().UnicastAddresses) {
      if ($unicast.Address.AddressFamily -ne [System.Net.Sockets.AddressFamily]::InterNetwork) { continue }
      $ip = $unicast.Address.IPAddressToString
      if ($ip -like '127.*' -or $ip -like '169.254.*' -or $ip -eq '0.0.0.0') { continue }
      $candidates += $ip
    }
  }
  $preferred = $candidates | Where-Object { $_ -like '192.168.*' } | Select-Object -First 1
  if (-not $preferred) { $preferred = $candidates | Where-Object { $_ -like '10.*' } | Select-Object -First 1 }
  if (-not $preferred) { $preferred = $candidates | Select-Object -First 1 }
  return $preferred
}

function Get-ErrorStatus {
  param($ErrorRecord)
  try { return [int]$ErrorRecord.Exception.Response.StatusCode } catch { return 0 }
}

$stamp = Get-Date -Format "yyyyMMdd-HHmmss"
$evidenceDir = Join-Path $repoRoot "artifacts\smoke-local-hub\$stamp"
$runDir = Join-Path ([IO.Path]::GetTempPath()) ("renamehub-smoke-" + [guid]::NewGuid().ToString("N"))
$dataDir = Join-Path $runDir "data"
$filesDir = Join-Path $runDir "files"
$stdoutLog = Join-Path $runDir "hub.stdout.log"
$stderrLog = Join-Path $runDir "hub.stderr.log"
New-Item -ItemType Directory -Force -Path $dataDir, $filesDir, $evidenceDir | Out-Null

$firstFile = Join-Path $filesDir "001-alpha.txt"
$secondFile = Join-Path $filesDir "002-beta.txt"
Set-Content -LiteralPath $firstFile -Value "test" -Encoding ASCII
Set-Content -LiteralPath $secondFile -Value "test" -Encoding ASCII

$argLine = (@(
  "--host", "127.0.0.1",
  "--port", [string]$Port,
  "--web-root", $webRoot,
  "--data-dir", $dataDir
) | ForEach-Object { Quote-Arg ([string]$_) }) -join " "

$process = Start-Process -FilePath $exe -ArgumentList $argLine -PassThru -WindowStyle Hidden `
  -RedirectStandardOutput $stdoutLog -RedirectStandardError $stderrLog
$script:baseUrl = "http://127.0.0.1:$Port"
$result = [ordered]@{
  started_at = (Get-Date).ToString("o")
  port = $Port
  version = $null
  token_injected = $false
  unauthenticated_status = $null
  drive_count = 0
  listed_files = 0
  preview_ready = 0
  apply_state = $null
  renamed = $false
  job_detail_items = 0
  job_detail_old_name = $null
  job_detail_can_undo = $false
  undo_state = $null
  restored = $false
  lan = [bool]$Lan
  lan_address = $null
  lan_token_in_page = $null
  lan_unauthenticated_status = $null
  lan_login_status = $null
  lan_api_status = $null
  lan_bad_origin_status = $null
  lan_csrf_status = $null
  lan_disable_status = $null
  lan_port_released = $null
  passed = $false
}
$lanProcess = $null
$lanPassed = $true

try {
  $ready = $false
  for ($attempt = 0; $attempt -lt 50; $attempt++) {
    try {
      $health = Invoke-RestMethod -Uri ($script:baseUrl + "/api/v1/health") -TimeoutSec 2
      if ($health.ok) {
        $ready = $true
        break
      }
    } catch {
      Start-Sleep -Milliseconds 300
    }
  }
  if (-not $ready) {
    throw "local hub did not become ready"
  }
  $result.version = $health.data.version

  $index = Invoke-WebRequest -Uri ($script:baseUrl + "/") -UseBasicParsing -TimeoutSec 10
  $tokenMatch = [regex]::Match($index.Content, 'name="rh-token" content="([0-9a-f]+)"')
  if (-not $tokenMatch.Success) {
    throw "token was not injected into the local page"
  }
  $result.token_injected = $true
  $headers = @{ "X-RH-Token" = $tokenMatch.Groups[1].Value }

  try {
    $null = Invoke-RestMethod -Uri ($script:baseUrl + "/api/v1/drives") -TimeoutSec 5
  } catch {
    $result.unauthenticated_status = [int]$_.Exception.Response.StatusCode
  }

  $drives = Invoke-Json -Path "/api/v1/drives" -Headers $headers
  $result.drive_count = $drives.data.drives.Count

  $listPath = "/api/v1/fs/list?path=" + [uri]::EscapeDataString($filesDir) + "&limit=50"
  $listing = Invoke-Json -Path $listPath -Headers $headers
  $result.listed_files = $listing.data.entries.Count

  $requestBody = @{
    paths = @($firstFile, $secondFile)
    rules = @(@{ type = "strip_prefix"; pattern = "^[0-9]+[-_ ]+" })
  } | ConvertTo-Json -Depth 5
  $requestBytes = [Text.Encoding]::UTF8.GetBytes($requestBody)

  $preview = Invoke-Json -Path "/api/v1/preview" -Method "POST" -Headers $headers -Body $requestBytes
  $result.preview_ready = $preview.data.summary.ready

  $job = Invoke-Json -Path "/api/v1/jobs" -Method "POST" -Headers $headers -Body $requestBytes
  $result.apply_state = $job.data.state
  $result.renamed = (Test-Path -LiteralPath (Join-Path $filesDir "alpha.txt")) -and
    -not (Test-Path -LiteralPath $firstFile)

  $detail = Invoke-Json -Path ("/api/v1/jobs/" + $job.data.id) -Headers $headers
  $result.job_detail_items = $detail.data.items.Count
  $result.job_detail_old_name = $detail.data.items[0].old_name
  $result.job_detail_can_undo = [bool]$detail.data.can_undo

  $undo = Invoke-Json -Path ("/api/v1/jobs/" + $job.data.id + "/undo") -Method "POST" -Headers $headers -Body ([Text.Encoding]::UTF8.GetBytes("{}"))
  $result.undo_state = $undo.data.state
  $result.restored = Test-Path -LiteralPath $firstFile

  $result.passed =
    ($result.version -eq "0.1.0") -and
    $result.token_injected -and
    ($result.unauthenticated_status -eq 401) -and
    ($result.drive_count -gt 0) -and
    ($result.listed_files -eq 2) -and
    ($result.preview_ready -eq 2) -and
    ($result.apply_state -eq "succeeded") -and
    $result.renamed -and
    ($result.job_detail_items -eq 2) -and
    ($result.job_detail_old_name -eq "001-alpha.txt") -and
    $result.job_detail_can_undo -and
    ($result.undo_state -eq "undone") -and
    $result.restored
  if (-not $result.passed) {
    throw "smoke assertions failed"
  }

  if ($Lan) {
    $lanIp = Get-LanIPv4
    $result.lan_address = $lanIp
    if (-not $lanIp) {
      throw "no non-loopback IPv4 address available for the LAN smoke"
    }
    $lanBase = "http://" + $lanIp + ":" + $LanPort
    $lanDataDir = Join-Path $runDir "data-lan"
    $lanStdout = Join-Path $runDir "hub-lan.stdout.log"
    $lanStderr = Join-Path $runDir "hub-lan.stderr.log"
    New-Item -ItemType Directory -Force -Path $lanDataDir | Out-Null
    $lanArgs = (@(
      "--host", "0.0.0.0",
      "--allow-lan", "--lan-confirm", "ENABLE LAN ACCESS",
      "--port", [string]$LanPort,
      "--web-root", $webRoot,
      "--data-dir", $lanDataDir
    ) | ForEach-Object { Quote-Arg ([string]$_) }) -join " "
    $lanProcess = Start-Process -FilePath $exe -ArgumentList $lanArgs -PassThru -WindowStyle Hidden `
      -RedirectStandardOutput $lanStdout -RedirectStandardError $lanStderr

    $lanReady = $false
    for ($attempt = 0; $attempt -lt 60; $attempt++) {
      try {
        $lanStatus = Invoke-RestMethod -Uri ($lanBase + "/api/v1/auth/status") -TimeoutSec 2
        if ($lanStatus.ok -and $lanStatus.data.mode -eq "lan") { $lanReady = $true; break }
      } catch {
        Start-Sleep -Milliseconds 250
      }
    }
    if (-not $lanReady) { throw "LAN Hub did not become ready on $lanBase" }

    $lanPage = Invoke-WebRequest -Uri ($lanBase + "/") -UseBasicParsing -TimeoutSec 10
    $result.lan_token_in_page = [bool]([regex]::IsMatch($lanPage.Content, 'name="rh-token"') -or [regex]::IsMatch($lanPage.Content, '__RH_TOKEN__'))

    try {
      $null = Invoke-RestMethod -Uri ($lanBase + "/api/v1/drives") -TimeoutSec 5
      $result.lan_unauthenticated_status = 200
    } catch {
      $result.lan_unauthenticated_status = Get-ErrorStatus $_
    }

    $oncePath = Join-Path $lanDataDir "lan-credentials-once.txt"
    $onceText = Get-Content -LiteralPath $oncePath -Raw
    $lanUser = [regex]::Match($onceText, '(?m)^username:\s*(\S+)\s*$').Groups[1].Value
    $lanPass = [regex]::Match($onceText, '(?m)^password:\s*(\S+)\s*$').Groups[1].Value
    $loginBody = (@{ username = $lanUser; password = $lanPass } | ConvertTo-Json -Compress)
    $lanSession = $null
    try {
      $loginResponse = Invoke-RestMethod -Uri ($lanBase + "/api/v1/auth/login") -Method "POST" -ContentType "application/json" -Body $loginBody -SessionVariable lanSession -TimeoutSec 10
      $result.lan_login_status = 200
    } catch {
      $result.lan_login_status = Get-ErrorStatus $_
    }

    try {
      $lanDrives = Invoke-RestMethod -Uri ($lanBase + "/api/v1/drives") -WebSession $lanSession -TimeoutSec 10
      $result.lan_api_status = $(if ($lanDrives.ok) { 200 } else { 500 })
    } catch {
      $result.lan_api_status = Get-ErrorStatus $_
    }

    $selectionBody = [Text.Encoding]::UTF8.GetBytes('{"paths":[]}')
    try {
      $null = Invoke-RestMethod -Uri ($lanBase + "/api/v1/selection") -Method "POST" -ContentType "application/json" -Body $selectionBody -WebSession $lanSession -Headers @{ Origin = "http://evil.example" } -TimeoutSec 10
      $result.lan_bad_origin_status = 200
    } catch {
      $result.lan_bad_origin_status = Get-ErrorStatus $_
    }
    try {
      $null = Invoke-RestMethod -Uri ($lanBase + "/api/v1/selection") -Method "POST" -ContentType "application/json" -Body $selectionBody -WebSession $lanSession -TimeoutSec 10
      $result.lan_csrf_status = 200
    } catch {
      $result.lan_csrf_status = Get-ErrorStatus $_
    }
    try {
      $null = Invoke-RestMethod -Uri ($lanBase + "/api/v1/lan/disable") -Method "POST" -ContentType "application/json" -Body ([Text.Encoding]::UTF8.GetBytes("{}")) -WebSession $lanSession -Headers @{ Origin = $lanBase } -TimeoutSec 10
      $result.lan_disable_status = 200
    } catch {
      $result.lan_disable_status = Get-ErrorStatus $_
    }
    $released = $false
    for ($attempt = 0; $attempt -lt 40; $attempt++) {
      Start-Sleep -Milliseconds 200
      try {
        $probe = Invoke-RestMethod -Uri ("http://127.0.0.1:" + $LanPort + "/api/v1/auth/status") -TimeoutSec 1
        if ($probe.ok -and $probe.data.mode -eq "loopback") {
          try {
            $null = Invoke-RestMethod -Uri ($lanBase + "/api/v1/auth/status") -TimeoutSec 1
          } catch {
            $released = $true
            break
          }
        }
      } catch { }
    }
    $result.lan_port_released = $released
    $lanPassed =
      (-not $result.lan_token_in_page) -and
      ($result.lan_unauthenticated_status -eq 401) -and
      ($result.lan_login_status -eq 200) -and
      ($result.lan_api_status -eq 200) -and
      ($result.lan_bad_origin_status -eq 403) -and
      ($result.lan_csrf_status -eq 403) -and
      ($result.lan_disable_status -eq 200) -and
      $released
    if (-not $lanPassed) {
      throw "LAN smoke assertions failed"
    }
  }
  Write-Host "SMOKE_PASS=yes"
} catch {
  if ($Lan) { $lanPassed = $false }
  $result.error = $_.Exception.Message
  Write-Host ("SMOKE_FAIL=" + $_.Exception.Message)
  if (Test-Path -LiteralPath $stdoutLog) {
    Get-Content -LiteralPath $stdoutLog | ForEach-Object { Write-Host $_ }
  }
  if (Test-Path -LiteralPath $stderrLog) {
    Get-Content -LiteralPath $stderrLog | ForEach-Object { Write-Host $_ }
  }
} finally {
  $result.finished_at = (Get-Date).ToString("o")
  if ($process -and -not $process.HasExited) {
    Stop-Process -Id $process.Id -Force -ErrorAction SilentlyContinue
  }
  if ($lanProcess -and -not $lanProcess.HasExited) {
    Stop-Process -Id $lanProcess.Id -Force -ErrorAction SilentlyContinue
  }
  Start-Sleep -Milliseconds 300
  if (Test-Path -LiteralPath $stdoutLog) {
    Copy-Item -LiteralPath $stdoutLog -Destination (Join-Path $evidenceDir "hub.stdout.log") -Force
  }
  if (Test-Path -LiteralPath $stderrLog) {
    Copy-Item -LiteralPath $stderrLog -Destination (Join-Path $evidenceDir "hub.stderr.log") -Force
  }
  if ($Lan -and (Test-Path -LiteralPath $runDir)) {
    $lanStdout = Join-Path $runDir "hub-lan.stdout.log"
    $lanStderr = Join-Path $runDir "hub-lan.stderr.log"
    if (Test-Path -LiteralPath $lanStdout) {
      Copy-Item -LiteralPath $lanStdout -Destination (Join-Path $evidenceDir "hub-lan.stdout.log") -Force
    }
    if (Test-Path -LiteralPath $lanStderr) {
      Copy-Item -LiteralPath $lanStderr -Destination (Join-Path $evidenceDir "hub-lan.stderr.log") -Force
    }
  }
  if ($Lan) {
    $result.lan_passed = $lanPassed
  }
  $result | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath (Join-Path $evidenceDir "result.json") -Encoding UTF8
  if (Test-Path -LiteralPath $runDir) {
    Remove-Item -LiteralPath $runDir -Recurse -Force -ErrorAction SilentlyContinue
  }
}

if (-not $result.passed -or -not $lanPassed) {
  exit 1
}
