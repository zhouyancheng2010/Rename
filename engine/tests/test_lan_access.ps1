# LAN access / login / CSRF integration test for the RenameHub Local Hub
# (WEB-007 / DEP-015).
#
# Uses isolated ports (18438/18439) and temporary data directories; it never
# touches an existing Hub on 18420 or the control plane on 18081.
#
# Scenarios:
#   A. default loopback mode (token in page, X-RH-Token, no LAN listener)
#   B. explicit LAN startup: non-loopback bind, no token in page, 401 without
#      session, login, cookies, Origin/CSRF checks, logout, disable releases port
#   C. runtime enable from loopback via API, local-control disable
#   D. session expiry
#   E. CLI safety gates (non-loopback without --allow-lan, missing confirmation,
#      TLS flags refused, --tls-proxy without allowed origin, invalid address)
#
# The script never prints passwords, tokens or cookies.
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File .\engine\tests\test_lan_access.ps1
#   pwsh -NoProfile -File .\engine\tests\test_lan_access.ps1 -HubExe <path> -WebRoot <path>

[CmdletBinding()]
param(
  [int]$LoopbackPort = 18438,
  [int]$LanPort = 18439,
  [string]$HubExe = '',
  [string]$WebRoot = '',
  [string]$EvidenceRoot = ''
)

$ErrorActionPreference = 'Stop'
# Windows PowerShell 5.1 does not load System.Net.Http by default.
try { Add-Type -AssemblyName System.Net.Http -ErrorAction Stop } catch { }
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if (-not $HubExe) { $HubExe = Join-Path $repoRoot 'build\bin\Release\rh-hub.exe' }
if (-not $WebRoot) { $WebRoot = Join-Path $repoRoot 'build\web' }
if (-not (Test-Path -LiteralPath $HubExe -PathType Leaf)) {
  throw "rh-hub.exe not found at $HubExe; build the C++ targets first or pass -HubExe"
}
if (-not (Test-Path -LiteralPath (Join-Path $WebRoot 'index.html') -PathType Leaf)) {
  throw "web build not found at $WebRoot; build the web frontend first or pass -WebRoot"
}
$HubExe = (Resolve-Path -LiteralPath $HubExe).Path
$WebRoot = (Resolve-Path -LiteralPath $WebRoot).Path

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
if (-not $EvidenceRoot) { $EvidenceRoot = Join-Path $repoRoot "build\lan-access-test\$stamp" }
New-Item -ItemType Directory -Force -Path $EvidenceRoot | Out-Null
$runRoot = Join-Path $EvidenceRoot 'run'
New-Item -ItemType Directory -Force -Path $runRoot | Out-Null

$script:Failures = New-Object System.Collections.ArrayList
$script:Passes = 0
$script:Secrets = New-Object System.Collections.ArrayList

function Write-Check {
  param([bool]$Condition, [string]$Message)
  if ($Condition) {
    $script:Passes++
    Write-Host "  PASS: $Message" -ForegroundColor Green
  } else {
    [void]$script:Failures.Add($Message)
    Write-Host "  FAIL: $Message" -ForegroundColor Red
  }
}

function Write-Section {
  param([string]$Title)
  Write-Host ''
  Write-Host "== $Title ==" -ForegroundColor Cyan
}

function Quote-Arg {
  param([string]$Value)
  if ($Value -match '[\s"]') {
    return '"' + ($Value -replace '"', '\"') + '"'
  }
  return $Value
}

function Invoke-Hub {
  param(
    [string]$BaseUrl,
    [string]$Path,
    [string]$Method = 'GET',
    [hashtable]$Headers = @{},
    $Body = $null,
    [int]$TimeoutMs = 10000
  )
  $handler = [System.Net.Http.HttpClientHandler]::new()
  $handler.UseCookies = $false
  $handler.AllowAutoRedirect = $false
  $handler.UseProxy = $false
  $client = [System.Net.Http.HttpClient]::new($handler)
  $client.Timeout = [TimeSpan]::FromMilliseconds($TimeoutMs)
  try {
    $httpMethod = [System.Net.Http.HttpMethod]::new($Method)
    $uri = [System.Uri]::new($BaseUrl + $Path)
    $request = [System.Net.Http.HttpRequestMessage]::new($httpMethod, $uri)
    if ($null -ne $Body) {
      $request.Content = [System.Net.Http.StringContent]::new($Body, [Text.Encoding]::UTF8, 'application/json')
    }
    foreach ($key in @($Headers.Keys)) {
      $value = [string]$Headers[$key]
      if ($key -ieq 'Host') {
        $request.Headers.Host = $value
      } elseif ($key -ieq 'Content-Type') {
        # StringContent already carries the JSON content type.
      } else {
        $null = $request.Headers.TryAddWithoutValidation($key, $value)
      }
    }
    $response = $client.SendAsync($request).GetAwaiter().GetResult()
    $status = [int]$response.StatusCode
    $text = $response.Content.ReadAsStringAsync().GetAwaiter().GetResult()
    $setCookie = @()
    try { $setCookie = @($response.Headers.GetValues('Set-Cookie')) } catch { }
    $retryAfter = $null
    try { $retryAfter = @($response.Headers.GetValues('Retry-After'))[0] } catch { }
    $json = $null
    if ($text) {
      try { $json = $text | ConvertFrom-Json } catch { }
    }
    $response.Dispose()
    $request.Dispose()
    return [pscustomobject]@{
      Status = $status
      Text = $text
      Json = $json
      SetCookie = $setCookie
      RetryAfter = $retryAfter
      Error = ''
    }
  } catch {
    return [pscustomobject]@{
      Status = 0
      Text = ''
      Json = $null
      SetCookie = @()
      RetryAfter = $null
      Error = $_.Exception.Message
    }
  } finally {
    $client.Dispose()
  }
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
  if ($preferred) { return $preferred }
  $preferred = $candidates | Where-Object { $_ -like '10.*' } | Select-Object -First 1
  if ($preferred) { return $preferred }
  $preferred = $candidates | Where-Object { $_ -match '^172\.(1[6-9]|2[0-9]|3[01])\.' } | Select-Object -First 1
  if ($preferred) { return $preferred }
  $preferred = $candidates | Where-Object { $_ -match '^100\.(6[4-9]|[7-9][0-9]|1[01][0-9]|12[0-7])\.' } | Select-Object -First 1
  if ($preferred) { return $preferred }
  return ($candidates | Select-Object -First 1)
}

function Get-ListenerAddresses {
  param([int]$Port)
  $connections = Get-NetTCPConnection -State Listen -LocalPort $Port -ErrorAction SilentlyContinue
  if (-not $connections) { return @() }
  return @($connections | ForEach-Object { $_.LocalAddress } | Sort-Object -Unique)
}

function Test-PortFree {
  param([int]$Port)
  return (@(Get-ListenerAddresses -Port $Port).Count -eq 0)
}

function Wait-PortFree {
  param([int]$Port, [int]$TimeoutMs = 8000)
  $deadline = (Get-Date).AddMilliseconds($TimeoutMs)
  while ((Get-Date) -lt $deadline) {
    if (Test-PortFree -Port $Port) { return $true }
    Start-Sleep -Milliseconds 150
  }
  return $false
}

function Wait-ListenerState {
  param([int]$Port, [string]$Mode, [int]$TimeoutMs = 10000)
  $deadline = (Get-Date).AddMilliseconds($TimeoutMs)
  while ((Get-Date) -lt $deadline) {
    $addresses = @(Get-ListenerAddresses -Port $Port)
    $nonLoopback = @($addresses | Where-Object { $_ -notlike '127.*' -and $_ -ne '::1' })
    if ($Mode -eq 'lan') {
      if ($nonLoopback.Count -gt 0) { return $true }
    } else {
      if ($addresses.Count -gt 0 -and $nonLoopback.Count -eq 0) { return $true }
    }
    Start-Sleep -Milliseconds 200
  }
  return $false
}

function Wait-HubMode {
  param([string]$BaseUrl, [string]$Mode, [int]$TimeoutMs = 12000)
  $deadline = (Get-Date).AddMilliseconds($TimeoutMs)
  while ((Get-Date) -lt $deadline) {
    $response = Invoke-Hub -BaseUrl $BaseUrl -Path '/api/v1/auth/status' -TimeoutMs 1500
    if ($response.Status -eq 200 -and $response.Json -and $response.Json.ok -eq $true -and $response.Json.data.mode -eq $Mode) {
      return $true
    }
    Start-Sleep -Milliseconds 200
  }
  return $false
}

function Start-Hub {
  param(
    [string]$Tag,
    [int]$Port,
    [string]$DataDir,
    [string[]]$ExtraArgs = @()
  )
  New-Item -ItemType Directory -Force -Path $DataDir | Out-Null
  $stdout = Join-Path $runRoot "$Tag.stdout.log"
  $stderr = Join-Path $runRoot "$Tag.stderr.log"
  $arguments = @('--port', [string]$Port, '--data-dir', $DataDir, '--web-root', $WebRoot) + $ExtraArgs
  $argLine = ($arguments | ForEach-Object { Quote-Arg ([string]$_) }) -join ' '
  $process = Start-Process -FilePath $HubExe -ArgumentList $argLine -PassThru -WindowStyle Hidden `
    -RedirectStandardOutput $stdout -RedirectStandardError $stderr
  return [pscustomobject]@{
    Process = $process
    Stdout = $stdout
    Stderr = $stderr
    Port = $Port
    Tag = $Tag
  }
}

function Wait-HubReady {
  param($Hub, [string]$BaseUrl, [int]$TimeoutMs = 15000)
  $deadline = (Get-Date).AddMilliseconds($TimeoutMs)
  while ((Get-Date) -lt $deadline) {
    if ($Hub.Process.HasExited) { return $false }
    $response = Invoke-Hub -BaseUrl $BaseUrl -Path '/api/v1/auth/status' -TimeoutMs 1200
    if ($response.Status -eq 200 -and $response.Json -and $response.Json.ok -eq $true) { return $true }
    Start-Sleep -Milliseconds 200
  }
  return $false
}

function Stop-Hub {
  param($Hub)
  if ($null -eq $Hub -or $null -eq $Hub.Process) { return }
  if (-not $Hub.Process.HasExited) {
    Stop-Process -Id $Hub.Process.Id -Force -ErrorAction SilentlyContinue
    try { [void]$Hub.Process.WaitForExit(4000) } catch { }
  }
}

function Read-OnceCredentials {
  param([string]$DataDir)
  $path = Join-Path $DataDir 'lan-credentials-once.txt'
  if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { return $null }
  $text = Get-Content -LiteralPath $path -Raw
  $userMatch = [regex]::Match($text, '(?m)^username:\s*(\S+)\s*$')
  $passMatch = [regex]::Match($text, '(?m)^password:\s*(\S+)\s*$')
  if (-not $userMatch.Success -or -not $passMatch.Success) { return $null }
  return [pscustomobject]@{
    Username = $userMatch.Groups[1].Value
    Password = $passMatch.Groups[1].Value
  }
}

function Invoke-Login {
  param([string]$BaseUrl, [string]$Username, [string]$Password, [hashtable]$Headers = @{})
  $body = @{ username = $Username; password = $Password } | ConvertTo-Json -Compress
  return Invoke-Hub -BaseUrl $BaseUrl -Path '/api/v1/auth/login' -Method 'POST' -Headers $Headers -Body $body
}

function Get-SessionCookie {
  param($Response)
  $joined = ($Response.SetCookie -join '; ')
  $match = [regex]::Match($joined, 'rh_session=([0-9a-f]+)')
  if ($match.Success) { return $match.Groups[1].Value }
  return ''
}

function Get-TokenFromPage {
  param([string]$Html)
  $match = [regex]::Match($Html, 'name="rh-token" content="([0-9a-f]+)"')
  if ($match.Success) { return $match.Groups[1].Value }
  return ''
}

function Get-HttpErrorMessage {
  param($Response)
  if ($Response.Json -and $Response.Json.code) { return [string]$Response.Json.code }
  return ''
}

function Start-ExpectExit {
  param([string]$Tag, [string[]]$Arguments, [int]$ExpectedExit, [string]$StderrNeedle = '')
  $stdout = Join-Path $runRoot "$Tag.stdout.log"
  $stderr = Join-Path $runRoot "$Tag.stderr.log"
  $argLine = ($Arguments | ForEach-Object { Quote-Arg ([string]$_) }) -join ' '
  $startInfo = New-Object System.Diagnostics.ProcessStartInfo
  $startInfo.FileName = $HubExe
  $startInfo.Arguments = $argLine
  $startInfo.UseShellExecute = $false
  $startInfo.CreateNoWindow = $true
  $startInfo.RedirectStandardOutput = $true
  $startInfo.RedirectStandardError = $true
  $startInfo.WorkingDirectory = (Split-Path -Parent $HubExe)
  $process = New-Object System.Diagnostics.Process
  $process.StartInfo = $startInfo
  [void]$process.Start()
  $stdoutText = $process.StandardOutput.ReadToEnd()
  $stderrText = $process.StandardError.ReadToEnd()
  $exited = $process.WaitForExit(12000)
  $exitCode = $null
  if ($exited) { $exitCode = $process.ExitCode } else { try { $process.Kill() } catch { } }
  $process.Dispose()
  Set-Content -LiteralPath $stdout -Value $stdoutText -Encoding UTF8 -ErrorAction SilentlyContinue
  Set-Content -LiteralPath $stderr -Value $stderrText -Encoding UTF8 -ErrorAction SilentlyContinue
  Write-Check ($exited -and $exitCode -eq $ExpectedExit) "$Tag exits with $ExpectedExit (actual: $(if ($exited) { $exitCode } else { 'timeout' }))"
  if ($StderrNeedle) {
    Write-Check ($stderrText -like "*$StderrNeedle*") "$Tag stderr mentions '$StderrNeedle'"
  }
}

$lanIp = Get-LanIPv4
$loopbackBase = "http://127.0.0.1:$LoopbackPort"
$lanBase = if ($lanIp) { "http://${lanIp}:$LanPort" } else { '' }

Write-Host "RenameHub LAN access test"
Write-Host "  hub:      $HubExe"
Write-Host "  web root: $WebRoot"
Write-Host "  loopback port: $LoopbackPort, LAN port: $LanPort"
Write-Host "  LAN address: $(if ($lanIp) { $lanIp } else { '(none detected)' })"
Write-Host "  evidence:  $EvidenceRoot"

if (-not (Test-PortFree -Port $LoopbackPort)) { throw "Port $LoopbackPort is already in use; refusing to run." }
if (-not (Test-PortFree -Port $LanPort)) { throw "Port $LanPort is already in use; refusing to run." }

$createdHubs = New-Object System.Collections.ArrayList

try {
  # -------------------------------------------------------------------------
  # A. Default loopback mode
  # -------------------------------------------------------------------------
  Write-Section 'A. Default loopback mode (WEB-003 / existing token compatibility)'
  $dataA = Join-Path $runRoot 'data-a'
  $hubA = Start-Hub -Tag 'a-loopback' -Port $LoopbackPort -DataDir $dataA
  [void]$createdHubs.Add($hubA)
  Write-Check (Wait-HubReady -Hub $hubA -BaseUrl $loopbackBase) 'loopback Hub becomes ready'
  $statusA = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/auth/status'
  Write-Check ($statusA.Status -eq 200 -and $statusA.Json.data.mode -eq 'loopback' -and $statusA.Json.data.auth_required -eq $false) 'auth/status reports loopback mode without login'
  Write-Check (Wait-ListenerState -Port $LoopbackPort -Mode 'loopback') 'listener is loopback only (127.0.0.1)'
  $pageA = Invoke-Hub -BaseUrl $loopbackBase -Path '/'
  $tokenA = Get-TokenFromPage -Html $pageA.Text
  Write-Check ($tokenA.Length -eq 64) 'loopback page embeds a per-process rh-token'
  $healthA = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/health'
  Write-Check ($healthA.Status -eq 200) 'loopback /api/v1/health is public (existing behaviour)'
  $unauthA = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/drives'
  Write-Check ($unauthA.Status -eq 401) 'loopback API rejects missing X-RH-Token with 401'
  $authA = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/drives' -Headers @{ 'X-RH-Token' = $tokenA }
  Write-Check ($authA.Status -eq 200) 'loopback API accepts X-RH-Token'
  $badHostA = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/drives' -Headers @{ 'X-RH-Token' = $tokenA; 'Host' = "evil.example:$LoopbackPort" }
  Write-Check ($badHostA.Status -eq 403 -and (Get-HttpErrorMessage $badHostA) -eq 'host_not_allowed') 'loopback rejects foreign Host header (DNS rebinding guard)'
  $badOriginA = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/drives' -Headers @{ 'X-RH-Token' = $tokenA; 'Origin' = 'http://evil.example' }
  Write-Check ($badOriginA.Status -eq 403 -and (Get-HttpErrorMessage $badOriginA) -eq 'origin_not_allowed') 'loopback rejects cross-origin Origin'
  $goodOriginA = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/drives' -Headers @{ 'X-RH-Token' = $tokenA; 'Origin' = $loopbackBase }
  Write-Check ($goodOriginA.Status -eq 200) 'loopback accepts same-origin Origin'
  $loginLoopback = Invoke-Login -BaseUrl $loopbackBase -Username 'admin' -Password 'irrelevant'
  Write-Check ($loginLoopback.Status -eq 409 -and (Get-HttpErrorMessage $loginLoopback) -eq 'lan_disabled') 'loopback login endpoint reports lan_disabled (409)'
  if ($lanIp) {
    $probeA = Invoke-Hub -BaseUrl "http://${lanIp}:$LoopbackPort" -Path '/api/v1/auth/status' -TimeoutMs 1500
    Write-Check ($probeA.Status -eq 0) 'loopback Hub is not reachable on the LAN address'
  }
  Stop-Hub -Hub $hubA
  Write-Check (Wait-PortFree -Port $LoopbackPort) 'port is released after loopback Hub stops'

  # -------------------------------------------------------------------------
  # B. Explicit LAN startup: auth, cookies, Origin/CSRF, logout, disable
  # -------------------------------------------------------------------------
  Write-Section 'B. Explicit LAN startup with login/session/Origin/CSRF (WEB-007 / DEP-015)'
  if (-not $lanIp) {
    Write-Host '  SKIP: no non-loopback IPv4 address detected; cannot exercise real LAN access.' -ForegroundColor Yellow
    [void]$script:Failures.Add('No non-loopback IPv4 address detected for LAN tests')
  } else {
    $dataB = Join-Path $runRoot 'data-b'
    $lanLoopbackBase = "http://127.0.0.1:$LanPort"
    $hubB = Start-Hub -Tag 'b-lan' -Port $LanPort -DataDir $dataB -ExtraArgs @(
      '--host', '0.0.0.0',
      '--allow-lan', '--lan-confirm', 'ENABLE LAN ACCESS',
      '--lan-max-failures', '3',
      '--lan-lockout-seconds', '2',
      '--lan-failure-window-seconds', '60',
      '--session-ttl-seconds', '90'
    )
    [void]$createdHubs.Add($hubB)
    Write-Check (Wait-HubReady -Hub $hubB -BaseUrl $lanLoopbackBase) 'LAN Hub becomes ready'
    Write-Check (Wait-ListenerState -Port $LanPort -Mode 'lan') 'Hub listens on a non-loopback address'
    $statusB = Invoke-Hub -BaseUrl $lanLoopbackBase -Path '/api/v1/auth/status'
    Write-Check ($statusB.Status -eq 200 -and $statusB.Json.data.mode -eq 'lan' -and $statusB.Json.data.auth_required -eq $true -and $statusB.Json.data.authenticated -eq $false) 'auth/status reports LAN mode and unauthenticated'
    Write-Check ($statusB.Json.data.setup_pending -eq $true) 'first LAN start reports pending one-time credentials'
    $stderrB = Get-Content -LiteralPath $hubB.Stderr -Raw
    Write-Check ($stderrB -like '*WARNING: LAN access is ENABLED*') 'Hub logs the LAN/HTTP warning'
    Write-Check ($stderrB -notlike '*password:*') 'Hub stderr does not contain the password'

    $pageLoopB = Invoke-Hub -BaseUrl $lanLoopbackBase -Path '/'
    $pageLanB = Invoke-Hub -BaseUrl $lanBase -Path '/'
    Write-Check ($pageLanB.Status -eq 200) 'LAN client can load the SPA shell'
    Write-Check (($pageLanB.Text -notmatch 'rh-token') -and ($pageLanB.Text -notmatch '__RH_TOKEN__')) 'LAN page does not embed rh-token or the bootstrap marker'
    Write-Check (($pageLoopB.Text -notmatch 'rh-token') -and ($pageLoopB.Text -notmatch '__RH_TOKEN__')) 'loopback page in LAN mode also has no embedded token'

    $healthB = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/health'
    Write-Check ($healthB.Status -eq 401) 'LAN /api/v1/health without session returns 401'
    $drivesB = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/drives'
    Write-Check ($drivesB.Status -eq 401) 'LAN /api/v1/drives without session returns 401'
    $jobsB = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/jobs'
    Write-Check ($jobsB.Status -eq 401) 'LAN /api/v1/jobs without session returns 401'
    $lanStatusUnauth = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/lan/status'
    Write-Check ($lanStatusUnauth.Status -eq 401) 'LAN /api/v1/lan/status without session returns 401'
    $oldTokenB = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/drives' -Headers @{ 'X-RH-Token' = $tokenA }
    Write-Check ($oldTokenB.Status -eq 401) 'LAN mode ignores the old loopback X-RH-Token'

    $creds = Read-OnceCredentials -DataDir $dataB
    Write-Check ($null -ne $creds -and $creds.Username.Length -gt 0 -and $creds.Password.Length -ge 16) 'one-time credentials file exists with username and strong password'
    if ($creds) { [void]$script:Secrets.Add($creds.Password) }
    $credentialsFileText = Get-Content -LiteralPath (Join-Path $dataB 'lan-auth.json') -Raw
    Write-Check ($credentialsFileText -notmatch [regex]::Escape($creds.Password)) 'lan-auth.json stores no plaintext password'
    Write-Check ($credentialsFileText -match '"password_algorithm":\s*"pbkdf2-hmac-sha256"') 'lan-auth.json records PBKDF2-HMAC-SHA256'

    # Wrong Origin on login is rejected before credentials are checked.
    $badOriginLogin = Invoke-Login -BaseUrl $lanBase -Username $creds.Username -Password $creds.Password -Headers @{ 'Origin' = 'http://evil.example' }
    Write-Check ($badOriginLogin.Status -eq 403 -and (Get-HttpErrorMessage $badOriginLogin) -eq 'origin_not_allowed') 'login with a foreign Origin is rejected (403)'

    # Rate limit: three failed logins from the LAN client reach the lockout.
    $fail1 = Invoke-Login -BaseUrl $lanBase -Username $creds.Username -Password 'wrong-1'
    $fail2 = Invoke-Login -BaseUrl $lanBase -Username $creds.Username -Password 'wrong-2'
    $fail3 = Invoke-Login -BaseUrl $lanBase -Username $creds.Username -Password 'wrong-3'
    Write-Check ($fail1.Status -eq 401 -and (Get-HttpErrorMessage $fail1) -eq 'invalid_credentials') 'first wrong password returns 401 invalid_credentials'
    Write-Check ($fail2.Status -eq 401) 'second wrong password returns 401'
    Write-Check ($fail3.Status -eq 429 -and (Get-HttpErrorMessage $fail3) -eq 'too_many_attempts') 'third wrong password triggers 429 lockout'
    Write-Check ($null -ne $fail3.RetryAfter -and [int]$fail3.RetryAfter -ge 1) 'lockout response carries Retry-After'
    $lockedCorrect = Invoke-Login -BaseUrl $lanBase -Username $creds.Username -Password $creds.Password
    Write-Check ($lockedCorrect.Status -eq 429) 'correct password is still refused while locked'
    Start-Sleep -Milliseconds 2300

    # Successful login (curl-style: no Origin header) issues an HttpOnly SameSite=Strict cookie.
    $loginOk = Invoke-Login -BaseUrl $lanBase -Username $creds.Username -Password $creds.Password
    $sessionCookie = Get-SessionCookie -Response $loginOk
    Write-Check ($loginOk.Status -eq 200 -and $sessionCookie.Length -eq 64) 'login succeeds after lockout expires and sets a session cookie'
    if ($sessionCookie) { [void]$script:Secrets.Add($sessionCookie) }
    $cookieHeader = ($loginOk.SetCookie -join '; ')
    Write-Check ($cookieHeader -match 'HttpOnly') 'session cookie is HttpOnly'
    Write-Check ($cookieHeader -match 'SameSite=Strict') 'session cookie is SameSite=Strict'
    Write-Check ($cookieHeader -match 'Path=/') 'session cookie is scoped to Path=/'
    Write-Check (-not (Test-Path -LiteralPath (Join-Path $dataB 'lan-credentials-once.txt'))) 'one-time credentials file is deleted after the first successful login'
    $authCookie = @{ 'Cookie' = "rh_session=$sessionCookie" }

    $statusAuthed = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/auth/status' -Headers $authCookie
    Write-Check ($statusAuthed.Json.data.authenticated -eq $true -and $statusAuthed.Json.data.username -eq $creds.Username) 'auth/status reports authenticated with the session cookie'
    $healthAuthed = Invoke-Hub -BaseUrl $lanLoopbackBase -Path '/api/v1/health' -Headers $authCookie
    Write-Check ($healthAuthed.Status -eq 200) 'authenticated session can read /api/v1/health from loopback'
    $drivesAuthed = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/drives' -Headers $authCookie
    Write-Check ($drivesAuthed.Status -eq 200) 'authenticated session can read /api/v1/drives over the LAN address'
    $lanStatusAuthed = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/lan/status' -Headers $authCookie
    Write-Check ($lanStatusAuthed.Status -eq 200 -and $lanStatusAuthed.Json.data.mode -eq 'lan' -and $lanStatusAuthed.Json.data.bind_address -eq '0.0.0.0') 'authenticated /api/v1/lan/status reports LAN mode and bind address'

    # Origin / CSRF checks on state-changing requests.
    $selectionBody = '{"paths":[]}'
    $badOriginPost = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/selection' -Method 'POST' -Headers @{ 'Cookie' = "rh_session=$sessionCookie"; 'Origin' = 'http://evil.example' } -Body $selectionBody
    Write-Check ($badOriginPost.Status -eq 403 -and (Get-HttpErrorMessage $badOriginPost) -eq 'origin_not_allowed') 'POST with foreign Origin is rejected (403 origin_not_allowed)'
    $noOriginPost = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/selection' -Method 'POST' -Headers @{ 'Cookie' = "rh_session=$sessionCookie" } -Body $selectionBody
    Write-Check ($noOriginPost.Status -eq 403 -and (Get-HttpErrorMessage $noOriginPost) -eq 'csrf_origin_required') 'POST without Origin/Referer is rejected (403 csrf_origin_required)'
    $goodOriginPost = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/selection' -Method 'POST' -Headers @{ 'Cookie' = "rh_session=$sessionCookie"; 'Origin' = $lanBase } -Body $selectionBody
    Write-Check ($goodOriginPost.Status -eq 200) 'POST with same-origin Origin succeeds'
    $refererPost = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/selection' -Method 'POST' -Headers @{ 'Cookie' = "rh_session=$sessionCookie"; 'Referer' = "$lanBase/#/files" } -Body $selectionBody
    Write-Check ($refererPost.Status -eq 200) 'POST with same-origin Referer succeeds'
    $badOriginGet = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/drives' -Headers @{ 'Cookie' = "rh_session=$sessionCookie"; 'Origin' = 'http://evil.example' }
    Write-Check ($badOriginGet.Status -eq 403) 'GET with foreign Origin is rejected'
    $goodOriginGet = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/drives' -Headers @{ 'Cookie' = "rh_session=$sessionCookie"; 'Origin' = $lanBase }
    Write-Check ($goodOriginGet.Status -eq 200) 'GET with same-origin Origin succeeds'

    # Logout invalidates the session.
    $logoutB = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/auth/logout' -Method 'POST' -Headers @{ 'Cookie' = "rh_session=$sessionCookie"; 'Origin' = $lanBase } -Body '{}'
    Write-Check ($logoutB.Status -eq 200) 'logout succeeds'
    $afterLogout = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/drives' -Headers $authCookie
    Write-Check ($afterLogout.Status -eq 401 -and (Get-HttpErrorMessage $afterLogout) -eq 'session_invalid') 'session cookie is rejected after logout'

    # Re-login, then disable via the authenticated LAN session.
    $loginAgain = Invoke-Login -BaseUrl $lanBase -Username $creds.Username -Password $creds.Password
    $cookie2 = Get-SessionCookie -Response $loginAgain
    Write-Check ($loginAgain.Status -eq 200 -and $cookie2.Length -eq 64) 'second login succeeds'
    $disableB = Invoke-Hub -BaseUrl $lanBase -Path '/api/v1/lan/disable' -Method 'POST' -Headers @{ 'Cookie' = "rh_session=$cookie2"; 'Origin' = $lanBase } -Body '{}'
    Write-Check ($disableB.Status -eq 200 -and $disableB.Json.data.mode -eq 'loopback') 'authenticated disable request succeeds'
    Write-Check (Wait-HubMode -BaseUrl $lanLoopbackBase -Mode 'loopback') 'Hub rebinds to loopback after disable'
    Write-Check (Wait-ListenerState -Port $LanPort -Mode 'loopback') 'non-loopback listener is gone after disable'
    $probeB = Invoke-Hub -BaseUrl "http://${lanIp}:$LanPort" -Path '/api/v1/auth/status' -TimeoutMs 1500
    Write-Check ($probeB.Status -eq 0) 'LAN address no longer accepts connections after disable'
    $pageAfterDisable = Invoke-Hub -BaseUrl $lanLoopbackBase -Path '/'
    $tokenAfterDisable = Get-TokenFromPage -Html $pageAfterDisable.Text
    Write-Check ($tokenAfterDisable.Length -eq 64) 'loopback page carries a fresh token after disable'
    $oldSessionAfterDisable = Invoke-Hub -BaseUrl $lanLoopbackBase -Path '/api/v1/drives' -Headers @{ 'Cookie' = "rh_session=$cookie2" }
    Write-Check ($oldSessionAfterDisable.Status -eq 401) 'old LAN session no longer works after disable'
    $newTokenAccess = Invoke-Hub -BaseUrl $lanLoopbackBase -Path '/api/v1/drives' -Headers @{ 'X-RH-Token' = $tokenAfterDisable }
    Write-Check ($newTokenAccess.Status -eq 200) 'loopback token works again after disable'
    $persistedAfterDisable = Get-Content -LiteralPath (Join-Path $dataB 'lan-access.json') -Raw | ConvertFrom-Json
    Write-Check ($persistedAfterDisable.enabled -eq $false) 'persisted LAN config is disabled after disable'
    Write-Check (-not (Test-Path -LiteralPath (Join-Path $dataB 'lan-control.token'))) 'local control token is removed after disable'
    $auditB = Get-Content -LiteralPath (Join-Path $dataB 'logs\hub-audit.log') -Raw
    Write-Check ($auditB -match '"event":"login_failure"') 'audit log records login_failure'
    Write-Check ($auditB -match '"event":"login_locked"') 'audit log records login_locked'
    Write-Check ($auditB -match '"event":"login_success"') 'audit log records login_success'
    Write-Check ($auditB -match '"event":"credentials_generated"') 'audit log records credentials_generated'
    Write-Check ($auditB -match '"event":"credentials_consumed"') 'audit log records credentials_consumed'
    Write-Check ($auditB -match '"event":"origin_rejected"') 'audit log records origin_rejected'
    Write-Check ($auditB -match '"event":"csrf_origin_required"') 'audit log records csrf_origin_required'
    Write-Check ($auditB -match '"event":"lan_enabled"') 'audit log records lan_enabled'
    Write-Check ($auditB -match '"event":"lan_disabled"') 'audit log records lan_disabled'
    Write-Check ($auditB -notmatch [regex]::Escape($creds.Password)) 'audit log contains no password'
    Write-Check ($auditB -notmatch [regex]::Escape($sessionCookie)) 'audit log contains no session token'
    Copy-Item -LiteralPath (Join-Path $dataB 'logs\hub-audit.log') -Destination (Join-Path $EvidenceRoot 'b-audit.log') -Force -ErrorAction SilentlyContinue
    Stop-Hub -Hub $hubB
    Write-Check (Wait-PortFree -Port $LanPort) 'port is released after LAN Hub stops'
  }

  # -------------------------------------------------------------------------
  # C. Runtime enable from loopback + local-control disable
  # -------------------------------------------------------------------------
  Write-Section 'C. Runtime enable via loopback API and local-control disable'
  if (-not $lanIp) {
    Write-Host '  SKIP: no LAN address available.' -ForegroundColor Yellow
  } else {
    $dataC = Join-Path $runRoot 'data-c'
    $hubC = Start-Hub -Tag 'c-runtime' -Port $LoopbackPort -DataDir $dataC
    [void]$createdHubs.Add($hubC)
    Write-Check (Wait-HubReady -Hub $hubC -BaseUrl $loopbackBase) 'loopback Hub becomes ready for runtime enable'
    $pageC = Invoke-Hub -BaseUrl $loopbackBase -Path '/'
    $tokenC = Get-TokenFromPage -Html $pageC.Text
    Write-Check ($tokenC.Length -eq 64) 'loopback token available for the enable API'
    $tokenHeaders = @{ 'X-RH-Token' = $tokenC }
    $badConfirm = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/lan/enable' -Method 'POST' -Headers $tokenHeaders -Body '{"confirm":"yes","bind_address":"0.0.0.0"}'
    Write-Check ($badConfirm.Status -eq 422 -and (Get-HttpErrorMessage $badConfirm) -eq 'confirmation_required') 'enable without the confirmation phrase is rejected (422)'
    $badBind = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/lan/enable' -Method 'POST' -Headers $tokenHeaders -Body '{"confirm":"ENABLE LAN ACCESS","bind_address":"127.0.0.1"}'
    Write-Check ($badBind.Status -eq 422 -and (Get-HttpErrorMessage $badBind) -eq 'invalid_bind_address') 'enable with a loopback bind address is rejected (422)'
    $badBind2 = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/lan/enable' -Method 'POST' -Headers $tokenHeaders -Body '{"confirm":"ENABLE LAN ACCESS","bind_address":"192.0.2.10"}'
    Write-Check ($badBind2.Status -eq 422 -and (Get-HttpErrorMessage $badBind2) -eq 'invalid_bind_address') 'enable with a non-local address is rejected (422)'
    $enableC = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/lan/enable' -Method 'POST' -Headers $tokenHeaders -Body '{"confirm":"ENABLE LAN ACCESS","bind_address":"0.0.0.0"}'
    $credsC = $null
    if ($enableC.Json -and $enableC.Json.data -and $enableC.Json.data.credentials) {
      $credsC = [pscustomobject]@{
        Username = [string]$enableC.Json.data.credentials.username
        Password = [string]$enableC.Json.data.credentials.password
      }
      [void]$script:Secrets.Add($credsC.Password)
    }
    Write-Check ($enableC.Status -eq 200 -and $enableC.Json.data.mode -eq 'lan' -and $enableC.Json.data.credentials -ne $null) 'runtime enable returns one-time credentials once'
    Write-Check (Wait-HubMode -BaseUrl $loopbackBase -Mode 'lan') 'Hub switches to LAN mode at runtime'
    Write-Check (Wait-ListenerState -Port $LoopbackPort -Mode 'lan') 'non-loopback listener appears after runtime enable'
    $pageLanC = Invoke-Hub -BaseUrl "http://${lanIp}:$LoopbackPort" -Path '/'
    Write-Check ($pageLanC.Status -eq 200 -and $pageLanC.Text -notmatch 'rh-token') 'runtime LAN page has no embedded token'
    $onceC = Read-OnceCredentials -DataDir $dataC
    Write-Check ($null -ne $onceC -and $credsC -and $onceC.Username -eq $credsC.Username -and $onceC.Password -eq $credsC.Password) 'one-time credentials file matches the enable response'
    $controlTokenC = ''
    $controlPathC = Join-Path $dataC 'lan-control.token'
    if (Test-Path -LiteralPath $controlPathC) { $controlTokenC = (Get-Content -LiteralPath $controlPathC -Raw).Trim() }
    Write-Check ($controlTokenC.Length -eq 64) 'local control token exists while LAN is enabled'
    $loginC = Invoke-Login -BaseUrl "http://${lanIp}:$LoopbackPort" -Username $credsC.Username -Password $credsC.Password -Headers @{ 'Origin' = "http://${lanIp}:$LoopbackPort" }
    $cookieC = Get-SessionCookie -Response $loginC
    Write-Check ($loginC.Status -eq 200 -and $cookieC.Length -eq 64) 'runtime LAN login with same-origin Origin succeeds'
    $drivesC = Invoke-Hub -BaseUrl "http://${lanIp}:$LoopbackPort" -Path '/api/v1/drives' -Headers @{ 'Cookie' = "rh_session=$cookieC" }
    Write-Check ($drivesC.Status -eq 200) 'runtime LAN API works with the session cookie'
    $disableC = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/lan/disable' -Method 'POST' -Headers @{ 'X-RH-Local-Control' = $controlTokenC } -Body '{}'
    Write-Check ($disableC.Status -eq 200 -and $disableC.Json.data.mode -eq 'loopback') 'local-control disable succeeds without a browser session'
    Write-Check (Wait-HubMode -BaseUrl $loopbackBase -Mode 'loopback') 'Hub returns to loopback after local-control disable'
    Write-Check (Wait-ListenerState -Port $LoopbackPort -Mode 'loopback') 'non-loopback listener is gone after local-control disable'
    $probeC = Invoke-Hub -BaseUrl "http://${lanIp}:$LoopbackPort" -Path '/api/v1/auth/status' -TimeoutMs 1500
    Write-Check ($probeC.Status -eq 0) 'LAN address no longer accepts connections after local-control disable'
    Write-Check (-not (Test-Path -LiteralPath $controlPathC)) 'local control token is removed after disable'
    $oldCookieC = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/drives' -Headers @{ 'Cookie' = "rh_session=$cookieC" }
    Write-Check ($oldCookieC.Status -eq 401) 'old LAN session is invalid after local-control disable'
    $pageAfterC = Invoke-Hub -BaseUrl $loopbackBase -Path '/'
    $tokenAfterC = Get-TokenFromPage -Html $pageAfterC.Text
    Write-Check ($tokenAfterC.Length -eq 64) 'loopback page embeds a token again after local-control disable'
    $auditC = Get-Content -LiteralPath (Join-Path $dataC 'logs\hub-audit.log') -Raw
    Write-Check ($auditC -match '"event":"lan_enabled"') 'runtime enable is audited'
    Write-Check ($auditC -match '"event":"lan_disabled"') 'local-control disable is audited'
    Stop-Hub -Hub $hubC
    Write-Check (Wait-PortFree -Port $LoopbackPort) 'port is released after runtime-toggle Hub stops'
  }

  # -------------------------------------------------------------------------
  # D. Session expiry
  # -------------------------------------------------------------------------
  Write-Section 'D. Session expiry'
  if (-not $lanIp) {
    Write-Host '  SKIP: no LAN address available.' -ForegroundColor Yellow
  } else {
    $dataD = Join-Path $runRoot 'data-d'
    $hubD = Start-Hub -Tag 'd-expiry' -Port $LoopbackPort -DataDir $dataD -ExtraArgs @(
      '--host', '0.0.0.0',
      '--allow-lan', '--lan-confirm', 'ENABLE LAN ACCESS',
      '--session-ttl-seconds', '2'
    )
    [void]$createdHubs.Add($hubD)
    Write-Check (Wait-HubReady -Hub $hubD -BaseUrl $loopbackBase) 'short-TTL LAN Hub becomes ready'
    $credsD = Read-OnceCredentials -DataDir $dataD
    $loginD = Invoke-Login -BaseUrl $loopbackBase -Username $credsD.Username -Password $credsD.Password
    $cookieD = Get-SessionCookie -Response $loginD
    Write-Check ($loginD.Status -eq 200 -and $cookieD.Length -eq 64) 'login succeeds with a short session TTL'
    $immediateD = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/drives' -Headers @{ 'Cookie' = "rh_session=$cookieD" }
    if ($immediateD.Status -ne 200) {
      Write-Host "  DEBUG immediate status=$($immediateD.Status) code=$(Get-HttpErrorMessage $immediateD) error=$($immediateD.Error)" -ForegroundColor Yellow
    }
    Write-Check ($immediateD.Status -eq 200) 'session works before expiry'
    Start-Sleep -Milliseconds 2400
    $expiredD = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/drives' -Headers @{ 'Cookie' = "rh_session=$cookieD" }
    Write-Check ($expiredD.Status -eq 401 -and (Get-HttpErrorMessage $expiredD) -eq 'session_invalid') 'expired session returns 401 session_invalid'
    $statusD = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/auth/status' -Headers @{ 'Cookie' = "rh_session=$cookieD" }
    Write-Check ($statusD.Json.data.authenticated -eq $false) 'auth/status reports unauthenticated after expiry'
    $auditD = Get-Content -LiteralPath (Join-Path $dataD 'logs\hub-audit.log') -Raw
    Write-Check ($auditD -match '"event":"session_expired"') 'session expiry is audited'
    Copy-Item -LiteralPath (Join-Path $dataD 'logs\hub-audit.log') -Destination (Join-Path $EvidenceRoot 'd-audit.log') -Force -ErrorAction SilentlyContinue
    Stop-Hub -Hub $hubD
    Write-Check (Wait-PortFree -Port $LoopbackPort) 'port is released after expiry-test Hub stops'
  }

  # -------------------------------------------------------------------------
  # E. Specific LAN interface bind + local-control disable over the LAN address
  # -------------------------------------------------------------------------
  Write-Section 'E. Specific LAN interface bind and local-control disable'
  if (-not $lanIp) {
    Write-Host '  SKIP: no LAN address available.' -ForegroundColor Yellow
  } else {
    $dataF = Join-Path $runRoot 'data-f'
    $specificBase = "http://${lanIp}:$LoopbackPort"
    $hubF = Start-Hub -Tag 'f-specific' -Port $LoopbackPort -DataDir $dataF -ExtraArgs @(
      '--host', $lanIp,
      '--allow-lan', '--lan-confirm', 'ENABLE LAN ACCESS',
      '--lan-max-failures', '5',
      '--lan-lockout-seconds', '2'
    )
    [void]$createdHubs.Add($hubF)
    Write-Check (Wait-HubReady -Hub $hubF -BaseUrl $specificBase) 'Hub bound to a specific LAN IP becomes ready'
    $statusF = Invoke-Hub -BaseUrl $specificBase -Path '/api/v1/auth/status'
    Write-Check ($statusF.Status -eq 200 -and $statusF.Json.data.mode -eq 'lan' -and $statusF.Json.data.bind_address -eq $lanIp) 'auth/status reports the specific LAN bind address'
    $loopbackProbeF = Invoke-Hub -BaseUrl $loopbackBase -Path '/api/v1/auth/status' -TimeoutMs 1200
    Write-Check ($loopbackProbeF.Status -eq 0) 'specific LAN bind does not listen on loopback'
    $pageF = Invoke-Hub -BaseUrl $specificBase -Path '/'
    Write-Check ($pageF.Status -eq 200 -and $pageF.Text -notmatch 'rh-token') 'specific LAN bind page has no embedded token'
    $credsF = Read-OnceCredentials -DataDir $dataF
    $loginF = Invoke-Login -BaseUrl $specificBase -Username $credsF.Username -Password $credsF.Password
    $cookieF = Get-SessionCookie -Response $loginF
    Write-Check ($loginF.Status -eq 200 -and $cookieF.Length -eq 64) 'login works on the specific LAN bind'
    $controlTokenF = ''
    $controlPathF = Join-Path $dataF 'lan-control.token'
    if (Test-Path -LiteralPath $controlPathF) { $controlTokenF = (Get-Content -LiteralPath $controlPathF -Raw).Trim() }
    Write-Check ($controlTokenF.Length -eq 64) 'local control token exists for the specific bind'
    $disableF = Invoke-Hub -BaseUrl $specificBase -Path '/api/v1/lan/disable' -Method 'POST' -Headers @{ 'X-RH-Local-Control' = $controlTokenF } -Body '{}'
    Write-Check ($disableF.Status -eq 200 -and $disableF.Json.data.mode -eq 'loopback') 'local-control disable over the LAN address succeeds'
    Write-Check (Wait-HubMode -BaseUrl $loopbackBase -Mode 'loopback') 'Hub returns to loopback after disabling a specific bind'
    $probeAfterF = Invoke-Hub -BaseUrl $specificBase -Path '/api/v1/auth/status' -TimeoutMs 1500
    Write-Check ($probeAfterF.Status -eq 0) 'specific LAN address is released after disable'
    Write-Check (-not (Test-Path -LiteralPath $controlPathF)) 'local control token is removed after specific-bind disable'
    Stop-Hub -Hub $hubF
    Write-Check (Wait-PortFree -Port $LoopbackPort) 'port is released after specific-bind Hub stops'
  }

  # -------------------------------------------------------------------------
  # F. CLI safety gates
  # -------------------------------------------------------------------------
  Write-Section 'F. CLI safety gates'
  $gateData = Join-Path $runRoot 'data-e'
  New-Item -ItemType Directory -Force -Path $gateData | Out-Null
  Start-ExpectExit -Tag 'e-nonloopback-no-allow' -ExpectedExit 2 -StderrNeedle 'without --allow-lan' -Arguments @(
    '--host', '0.0.0.0', '--port', [string]$LoopbackPort, '--data-dir', $gateData, '--web-root', $WebRoot
  )
  Start-ExpectExit -Tag 'e-allow-no-confirm' -ExpectedExit 2 -StderrNeedle '--lan-confirm' -Arguments @(
    '--host', '0.0.0.0', '--allow-lan', '--port', [string]$LoopbackPort, '--data-dir', $gateData, '--web-root', $WebRoot
  )
  Start-ExpectExit -Tag 'e-wrong-confirm' -ExpectedExit 2 -StderrNeedle '--lan-confirm' -Arguments @(
    '--host', '0.0.0.0', '--allow-lan', '--lan-confirm', 'WRONG PHRASE', '--port', [string]$LoopbackPort, '--data-dir', $gateData, '--web-root', $WebRoot
  )
  Start-ExpectExit -Tag 'e-tls-unsupported' -ExpectedExit 2 -StderrNeedle 'TLS is not supported' -Arguments @(
    '--host', '127.0.0.1', '--port', [string]$LoopbackPort, '--data-dir', $gateData, '--web-root', $WebRoot,
    '--tls-cert', 'cert.pem', '--tls-key', 'key.pem'
  )
  Start-ExpectExit -Tag 'e-tls-proxy-no-origin' -ExpectedExit 2 -StderrNeedle '--tls-proxy requires' -Arguments @(
    '--host', '127.0.0.1', '--port', [string]$LoopbackPort, '--data-dir', $gateData, '--web-root', $WebRoot, '--tls-proxy'
  )
  Start-ExpectExit -Tag 'e-tls-proxy-loopback' -ExpectedExit 2 -StderrNeedle '--tls-proxy requires LAN mode' -Arguments @(
    '--host', '127.0.0.1', '--port', [string]$LoopbackPort, '--data-dir', $gateData, '--web-root', $WebRoot,
    '--tls-proxy', '--allowed-origin', 'https://renamehub.example.com'
  )
  Start-ExpectExit -Tag 'e-allow-lan-loopback-only' -ExpectedExit 2 -StderrNeedle 'cannot be combined' -Arguments @(
    '--host', '0.0.0.0', '--allow-lan', '--lan-confirm', 'ENABLE LAN ACCESS', '--loopback-only',
    '--port', [string]$LoopbackPort, '--data-dir', $gateData, '--web-root', $WebRoot
  )
  Start-ExpectExit -Tag 'e-invalid-address' -ExpectedExit 2 -StderrNeedle 'invalid LAN bind address' -Arguments @(
    '--host', '300.1.1.1', '--allow-lan', '--lan-confirm', 'ENABLE LAN ACCESS', '--port', [string]$LoopbackPort, '--data-dir', $gateData, '--web-root', $WebRoot
  )
  Start-ExpectExit -Tag 'e-nonlocal-address' -ExpectedExit 1 -Arguments @(
    '--host', '192.0.2.10', '--allow-lan', '--lan-confirm', 'ENABLE LAN ACCESS', '--port', [string]$LoopbackPort, '--data-dir', $gateData, '--web-root', $WebRoot
  )
  Write-Check (Wait-PortFree -Port $LoopbackPort) 'no listener is left behind by rejected starts'
} finally {
  foreach ($hub in $createdHubs) {
    Stop-Hub -Hub $hub
  }
  Start-Sleep -Milliseconds 300
  foreach ($port in @($LoopbackPort, $LanPort)) {
    $remaining = @(Get-ListenerAddresses -Port $port)
    if ($remaining.Count -gt 0) {
      Write-Host "WARNING: port $port still has listeners: $($remaining -join ', ')" -ForegroundColor Yellow
    }
  }
  # Copy logs (never secrets) into the evidence directory and remove the
  # temporary data directories that contain bootstrap credentials.
  foreach ($file in Get-ChildItem -LiteralPath $runRoot -Filter '*.log' -ErrorAction SilentlyContinue) {
    Copy-Item -LiteralPath $file.FullName -Destination (Join-Path $EvidenceRoot $file.Name) -Force -ErrorAction SilentlyContinue
  }
  Get-ChildItem -LiteralPath $runRoot -Directory -ErrorAction SilentlyContinue | Remove-Item -Recurse -Force -ErrorAction SilentlyContinue
  $summary = [ordered]@{
    timestamp = (Get-Date).ToString('o')
    hub = $HubExe
    web_root = $WebRoot
    loopback_port = $LoopbackPort
    lan_port = $LanPort
    lan_address = $lanIp
    passes = $script:Passes
    failures = @($script:Failures)
    passed = ($script:Failures.Count -eq 0)
    tls = 'not supported in this build (no OpenSSL); --tls-cert/--tls-key refused; use a TLS reverse proxy with --tls-proxy --allowed-origin'
  }
  $summary | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath (Join-Path $EvidenceRoot 'result.json') -Encoding UTF8
}

Write-Host ''
Write-Host ("RESULT: " + $(if ($script:Failures.Count -eq 0) { 'PASS' } else { 'FAIL' }) + " (" + $script:Passes + " checks passed, " + $script:Failures.Count + " failed)")
if ($script:Failures.Count -gt 0) {
  foreach ($failure in $script:Failures) { Write-Host "  FAILED: $failure" -ForegroundColor Red }
  Write-Host "EVIDENCE=$EvidenceRoot"
  exit 1
}
Write-Host "EVIDENCE=$EvidenceRoot"
Write-Host 'LAN_ACCESS_TEST_OK'
exit 0
