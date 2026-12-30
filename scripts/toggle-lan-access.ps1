<#
.SYNOPSIS
  Manages the explicit, default-off LAN access switch for the RenameHub Local
  Hub and desktop app.

.DESCRIPTION
  Default state is OFF: the Local Hub listens on 127.0.0.1 only and keeps its
  historical per-process page token (X-RH-Token). Enabling LAN access is an
  explicit, high-risk opt-in:

    * the Hub binds a non-loopback IPv4 address (0.0.0.0 or a local LAN IP);
    * the page token is removed from HTML and every API requires a login
      session (HttpOnly + SameSite=Strict cookie);
    * the first enable generates a one-time username/password and stores only
      a PBKDF2-HMAC-SHA256 hash in <data-dir>\lan-auth.json; the plaintext is
      written once to <data-dir>\lan-credentials-once.txt and deleted after the
      first successful login;
    * this build has NO built-in TLS/HTTPS. LAN traffic is plain HTTP. Use it
      only on a trusted network behind a firewall, or terminate TLS at a
      reverse proxy and run the Hub with --tls-proxy --allowed-origin.

  This script writes the desktop opt-in config and, when the Hub is already
  running, applies the change immediately through the local Hub API:
    * Enable  -> POST /api/v1/lan/enable  (loopback page token + confirmation)
    * Disable -> POST /api/v1/lan/disable (local control token; stops the
                 non-loopback listener immediately and returns to 127.0.0.1)
  The Hub persists its own opt-in in <data-dir>\lan-access.json so the switch
  survives restarts even without the desktop config. The script never changes
  the Windows firewall, never writes the registry and never prints passwords
  in -Json / -Force mode.

  Desktop config (consumed by apps/desktop/src/main.js):
      %APPDATA%\RenameHub\lan-access.json
  (override with -ConfigPath; if the desktop uses RENAMEHUB_USER_DATA, point
  -ConfigPath at <userData>\lan-access.json).

  Hub data directory (credentials, audit log, local control token):
      desktop-launched Hub: <userData>\data (usually %APPDATA%\RenameHub\data)
      direct Hub/service:   %LOCALAPPDATA%\RenameHub\data
  The script auto-detects whichever directory already holds a Hub
  lan-access-state.json; override with -DataDir (for the dev desktop it is
  usually build\dev-data or RENAMEHUB_DATA_DIR).

  Enable requires:
    * -BindAddress <non-loopback IPv4>  (for example 0.0.0.0 or a LAN address)
    * -ConfirmLanExposure               (explicit opt-in switch)
    * typing ENABLE LAN ACCESS at the prompt, unless -Force is also passed

  Examples:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Enable -BindAddress 0.0.0.0 -ConfirmLanExposure
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Enable -BindAddress 0.0.0.0 -ConfirmLanExposure -Force -Json
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Disable
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Status -Json

  Environment overrides (desktop process, take precedence over the config file):
    RENAMEHUB_LAN_ACCESS=1|0
    RENAMEHUB_LAN_CONFIRM=1
    RENAMEHUB_LAN_BIND=0.0.0.0

.NOTES
  ASCII-only so Windows PowerShell 5.1 reads it consistently on any code page.
#>
[CmdletBinding()]
param(
  [ValidateSet('Status', 'Enable', 'Disable')]
  [string]$Action = 'Status',
  [string]$BindAddress = '',
  [string]$ConfigPath = '',
  [string]$DataDir = '',
  [int]$Port = 18420,
  [switch]$ConfirmLanExposure,
  [switch]$Force,
  [switch]$NoApply,
  [switch]$Json
)

$ErrorActionPreference = 'Stop'
$defaultHubHost = '127.0.0.1'
$schemaVersion = 1
$requiredConfirmPhrase = 'ENABLE LAN ACCESS'

function Test-IsLoopbackHost {
  param([string]$HostValue)
  $value = ([string]$HostValue).Trim().ToLowerInvariant()
  if ($value -eq 'localhost' -or $value -eq '::1') {
    return $true
  }
  if ($value -match '^127\.\d{1,3}\.\d{1,3}\.\d{1,3}$') {
    return $true
  }
  return $false
}

function Test-IsIpv4Address {
  param([string]$Value)
  $candidate = ([string]$Value).Trim()
  if ($candidate -notmatch '^\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}$') {
    return $false
  }
  foreach ($part in $candidate.Split('.')) {
    $number = 0
    if (-not [int]::TryParse($part, [ref]$number)) {
      return $false
    }
    if ($number -lt 0 -or $number -gt 255) {
      return $false
    }
  }
  return $true
}

function Test-IsLanBindAddress {
  param([string]$Value)
  $candidate = ([string]$Value).Trim()
  if (-not $candidate) {
    return $false
  }
  if (Test-IsLoopbackHost -HostValue $candidate) {
    return $false
  }
  return (Test-IsIpv4Address -Value $candidate)
}

function Get-ConfigPath {
  param([string]$Requested)
  if ($Requested) {
    return [IO.Path]::GetFullPath($Requested)
  }
  return (Join-Path (Join-Path $env:APPDATA 'RenameHub') 'lan-access.json')
}

function Get-DataDir {
  param([string]$Requested)
  if ($Requested) {
    return [IO.Path]::GetFullPath($Requested)
  }
  # The desktop app launches the Hub with --data-dir <userData>\data
  # (%APPDATA%\RenameHub\data); a directly started Hub/service uses
  # %LOCALAPPDATA%\RenameHub\data. Prefer whichever directory already holds a
  # Hub runtime state file (written on every start), then fall back to the
  # desktop layout when the desktop profile exists.
  $desktopData = Join-Path (Join-Path $env:APPDATA 'RenameHub') 'data'
  $localData = Join-Path (Join-Path $env:LOCALAPPDATA 'RenameHub') 'data'
  foreach ($candidate in @($desktopData, $localData)) {
    if (Test-Path -LiteralPath (Join-Path $candidate 'lan-access-state.json') -PathType Leaf) {
      return $candidate
    }
    if (Test-Path -LiteralPath (Join-Path $candidate 'lan-control.token') -PathType Leaf) {
      return $candidate
    }
  }
  if (Test-Path -LiteralPath (Join-Path $env:APPDATA 'RenameHub') -PathType Container) {
    return $desktopData
  }
  return $localData
}

function Read-LanConfig {
  param([string]$Path)
  $result = [ordered]@{
    Present = $false
    Valid = $false
    Error = ''
    Data = $null
  }
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
    return $result
  }
  $result.Present = $true
  try {
    $text = [IO.File]::ReadAllText($Path, [Text.Encoding]::UTF8)
    $parsed = $text | ConvertFrom-Json
    $result.Data = $parsed
    $result.Valid = $true
  } catch {
    $result.Error = $_.Exception.Message
  }
  return $result
}

function Get-EnvironmentOverride {
  $access = [string]$env:RENAMEHUB_LAN_ACCESS
  $confirm = [string]$env:RENAMEHUB_LAN_CONFIRM
  $bind = [string]$env:RENAMEHUB_LAN_BIND
  return [pscustomobject]@{
    Access = $access.Trim().ToLowerInvariant()
    Confirm = $confirm.Trim().ToLowerInvariant()
    Bind = $bind.Trim()
    AnySet = [bool]($access -or $confirm -or $bind)
  }
}

function Get-EffectiveState {
  param(
    [string]$Path,
    [object]$ConfigInfo
  )
  $envOverride = Get-EnvironmentOverride
  $requested = $false
  $confirmed = $false
  $bindAddress = ''
  $source = 'default'
  $requireAuthentication = $false
  $configError = [string]$ConfigInfo.Error
  $enabledByEnv = $false

  if ($envOverride.Access -in @('0', 'false', 'off', 'no')) {
    $source = 'env-disabled'
  } elseif ($envOverride.Access -in @('1', 'true', 'on', 'yes')) {
    $requested = $true
    $confirmed = ($envOverride.Confirm -in @('1', 'true', 'on', 'yes'))
    $bindAddress = $envOverride.Bind
    $source = 'env'
    $requireAuthentication = $true
    $enabledByEnv = $true
  } elseif ($ConfigInfo.Present -and $ConfigInfo.Valid) {
    $data = $ConfigInfo.Data
    $requested = ($data.enabled -eq $true)
    $confirmed = ($data.confirmed -eq $true)
    $bindAddress = ([string]$data.bindAddress).Trim()
    $requireAuthentication = ($data.requireAuthentication -eq $true)
    $source = 'config'
    if ($data.requireAuthentication -ne $true) {
      $configError = 'config requireAuthentication must be true'
      $confirmed = $false
    }
  } elseif ($ConfigInfo.Present -and -not $ConfigInfo.Valid) {
    $source = 'config-invalid'
  }

  $enabled = $false
  $reason = 'disabled'
  if ($requested) {
    if (-not $confirmed) {
      $reason = 'not-confirmed'
    } elseif (-not (Test-IsLanBindAddress -Value $bindAddress)) {
      $reason = 'invalid-bind-address'
    } elseif (-not $requireAuthentication) {
      $reason = 'authentication-required'
    } else {
      $enabled = $true
      $reason = 'enabled'
    }
  }

  return [pscustomobject]@{
    ConfigPath = $Path
    ConfigPresent = $ConfigInfo.Present
    ConfigValid = $ConfigInfo.Valid
    ConfigError = $configError
    Source = $source
    Requested = $requested
    Confirmed = $confirmed
    BindAddress = $bindAddress
    RequireAuthentication = $requireAuthentication
    Enabled = $enabled
    Reason = $reason
    EffectiveHost = $(if ($enabled) { $bindAddress } else { $defaultHubHost })
    EnvAccess = $envOverride.Access
    EnvConfirm = $envOverride.Confirm
    EnvBind = $envOverride.Bind
    EnvOverride = $envOverride.AnySet
  }
}

function Invoke-HubRequest {
  param(
    [string]$Url,
    [string]$Method = 'GET',
    [hashtable]$Headers = @{},
    $Body = $null,
    [int]$TimeoutSec = 5
  )
  $parameters = @{
    Uri = $Url
    Method = $Method
    Headers = $Headers
    TimeoutSec = $TimeoutSec
    UseBasicParsing = $true
    ErrorAction = 'Stop'
  }
  if ($null -ne $Body) {
    $parameters.Body = [Text.Encoding]::UTF8.GetBytes($Body)
    $parameters.ContentType = 'application/json'
  }
  $status = 0
  $text = ''
  $ok = $false
  try {
    $response = Invoke-WebRequest @parameters
    $status = [int]$response.StatusCode
    $text = [string]$response.Content
    $ok = ($status -ge 200 -and $status -lt 300)
  } catch {
    if ($_.Exception.Response) {
      try { $status = [int]$_.Exception.Response.StatusCode } catch { $status = 0 }
      try {
        $stream = $_.Exception.Response.GetResponseStream()
        if ($stream) {
          $reader = New-Object IO.StreamReader($stream)
          $text = $reader.ReadToEnd()
          $reader.Close()
        }
      } catch { }
    }
  }
  $json = $null
  if ($text) {
    try { $json = $text | ConvertFrom-Json } catch { $json = $null }
  }
  return [pscustomobject]@{
    Ok = $ok
    Status = $status
    Text = $text
    Json = $json
  }
}

function Get-HubStatus {
  param([int]$HubPort, [string]$HubHost = '127.0.0.1')
  $response = Invoke-HubRequest -Url ("http://" + $HubHost + ":" + $HubPort + "/api/v1/auth/status") -TimeoutSec 3
  if ($response.Ok -and $response.Json -and $response.Json.ok -eq $true -and $response.Json.data) {
    return $response.Json.data
  }
  return $null
}

function Resolve-HubHost {
  param([int]$HubPort, [string]$HubDataDir)
  $direct = Get-HubStatus -HubPort $HubPort -HubHost '127.0.0.1'
  if ($direct) {
    return [pscustomobject]@{ Host = '127.0.0.1'; Status = $direct }
  }
  # A Hub bound to a specific LAN IP is not reachable on loopback; read its
  # runtime state file and probe the bound address instead.
  $statePath = Join-Path $HubDataDir 'lan-access-state.json'
  if (Test-Path -LiteralPath $statePath -PathType Leaf) {
    try {
      $state = Get-Content -LiteralPath $statePath -Raw | ConvertFrom-Json
      if ($state.mode -eq 'lan' -and $state.bind_address -and $state.bind_address -ne '0.0.0.0') {
        $probe = Get-HubStatus -HubPort $HubPort -HubHost ([string]$state.bind_address)
        if ($probe) {
          return [pscustomobject]@{ Host = [string]$state.bind_address; Status = $probe }
        }
      }
    } catch { }
  }
  return [pscustomobject]@{ Host = '127.0.0.1'; Status = $null }
}

function Get-LoopbackPageToken {
  param([int]$HubPort, [string]$HubHost = '127.0.0.1')
  $response = Invoke-HubRequest -Url ("http://" + $HubHost + ":" + $HubPort + "/") -TimeoutSec 3
  if (-not $response.Ok) { return '' }
  $match = [regex]::Match($response.Text, 'name="rh-token" content="([0-9a-f]+)"')
  if ($match.Success) { return $match.Groups[1].Value }
  return ''
}

function Get-LocalControlToken {
  param([string]$HubDataDir)
  $path = Join-Path $HubDataDir 'lan-control.token'
  if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { return '' }
  try {
    $token = ([IO.File]::ReadAllText($path, [Text.Encoding]::UTF8)).Trim()
    if ($token.Length -eq 64) { return $token }
  } catch { }
  return ''
}

function Write-HubLanConfig {
  param(
    [string]$HubDataDir,
    [bool]$Enabled,
    [string]$BindAddressValue
  )
  try {
    $path = Join-Path $HubDataDir 'lan-access.json'
    $dir = Split-Path -Parent $path
    if ($dir -and -not (Test-Path -LiteralPath $dir -PathType Container)) {
      New-Item -ItemType Directory -Force -Path $dir | Out-Null
    }
    $payload = [ordered]@{
      schema = $schemaVersion
      enabled = $Enabled
      confirmed = $Enabled
      bindAddress = $(if ($Enabled) { $BindAddressValue } else { '' })
      requireAuthentication = $true
      httpsRecommended = $true
      updatedAt = (Get-Date).ToString('o')
      updatedBy = [string]$env:USERNAME
      note = $(if ($Enabled) { 'Explicit LAN access opt-in (Hub persisted). Default is OFF.' } else { 'LAN access disabled; default OFF.' })
    }
    [IO.File]::WriteAllText($path, (($payload | ConvertTo-Json -Depth 5) + "`n"), (New-Object System.Text.UTF8Encoding($false)))
  } catch { }
}

function Write-WarningBlock {
  param([string]$BindAddressValue)
  if ($Json) {
    return
  }
  Write-Host ''
  Write-Host 'WARNING: LAN ACCESS IS AN EXPLICIT, HIGH-RISK OPT-IN' -ForegroundColor Yellow
  Write-Host '  * Default is OFF; the Local Hub only listens on 127.0.0.1.'
  Write-Host ('  * Enabling binds the Local Hub to ' + $BindAddressValue + ', exposing file operations to the network.')
  Write-Host '  * LAN mode removes the page token and requires a login session (HttpOnly cookie) for every API.'
  Write-Host '  * This build has NO built-in HTTPS/TLS: LAN traffic is unencrypted.'
  Write-Host '  * Only enable on a trusted network; restrict the port with Windows Firewall, or terminate TLS at a reverse proxy.'
  Write-Host '  * The first enable generates one-time credentials (data-dir\lan-credentials-once.txt); save them immediately.'
  Write-Host '  * Keep the machine firewall closed for this port unless you explicitly intend to expose it.'
  Write-Host ''
}

function Write-HubSummary {
  param([object]$Hub)
  if ($null -eq $Hub) {
    Write-Host 'Hub status    : not reachable on 127.0.0.1'
    return
  }
  Write-Host ('Hub status    : mode=' + $Hub.mode + ' bind=' + $Hub.bind_address + ' port=' + $Hub.port)
  Write-Host ('Hub auth      : required=' + $Hub.auth_required + ' tls=' + $Hub.tls + ' tls_proxy=' + $Hub.tls_proxy)
  Write-Host ('Hub setup     : pending=' + $Hub.setup_pending)
}

function Write-Result {
  param(
    [object]$State,
    [string]$ActionName,
    [string]$Message,
    [object]$Hub = $null,
    [object]$Apply = $null
  )
  if ($Json) {
    $payload = [pscustomobject]@{
      action = $ActionName
      message = $Message
      configPath = $State.ConfigPath
      configPresent = $State.ConfigPresent
      enabled = $State.Enabled
      requested = $State.Requested
      confirmed = $State.Confirmed
      bindAddress = $State.BindAddress
      effectiveHost = $State.EffectiveHost
      source = $State.Source
      reason = $State.Reason
      requireAuthentication = $State.RequireAuthentication
      envOverride = $State.EnvOverride
      hub = $(if ($Hub) { [pscustomobject]@{
        reachable = $true
        mode = $Hub.mode
        bindAddress = $Hub.bind_address
        port = $Hub.port
        authRequired = $Hub.auth_required
        tls = $Hub.tls
        tlsProxy = $Hub.tls_proxy
        setupPending = $Hub.setup_pending
      } } else { [pscustomobject]@{ reachable = $false } })
      apply = $Apply
    }
    $payload | ConvertTo-Json -Depth 6
    return
  }
  Write-Host ''
  Write-Host ('Action        : ' + $ActionName)
  Write-Host ('Message       : ' + $Message)
  Write-Host ('Config path   : ' + $State.ConfigPath)
  Write-Host ('Config exists : ' + $State.ConfigPresent + ' (valid=' + $State.ConfigValid + ')')
  Write-Host ('Requested     : ' + $State.Requested + ' (source=' + $State.Source + ')')
  Write-Host ('Confirmed     : ' + $State.Confirmed)
  Write-Host ('Bind address  : ' + $(if ($State.BindAddress) { $State.BindAddress } else { '(none)' }))
  Write-Host ('Effective     : ' + $(if ($State.Enabled) { 'LAN opt-in active; host=' + $State.EffectiveHost } else { 'OFF; effective host=' + $State.EffectiveHost }))
  Write-Host ('Reason        : ' + $State.Reason)
  if ($State.ConfigError) {
    Write-Host ('Config issue  : ' + $State.ConfigError)
  }
  if ($State.EnvOverride) {
    Write-Host ('Env override  : RENAMEHUB_LAN_ACCESS=' + $State.EnvAccess + ' RENAMEHUB_LAN_CONFIRM=' + $State.EnvConfirm + ' RENAMEHUB_LAN_BIND=' + $State.EnvBind)
  }
  Write-HubSummary -Hub $Hub
  if ($Apply) {
    Write-Host ('Hub apply     : ' + $Apply.status + $(if ($Apply.message) { ' (' + $Apply.message + ')' } else { '' }))
  }
}

$configPath = Get-ConfigPath -Requested $ConfigPath
$hubDataDir = Get-DataDir -Requested $DataDir
$configInfo = Read-LanConfig -Path $configPath
$state = Get-EffectiveState -Path $configPath -ConfigInfo $configInfo
$hubProbe = Resolve-HubHost -HubPort $Port -HubDataDir $hubDataDir
$hubBefore = $hubProbe.Status
$hubHost = $hubProbe.Host

try {
  if ($Action -eq 'Status') {
    Write-Result -State $state -ActionName 'Status' -Message 'Read-only status; nothing was changed.' -Hub $hubBefore
    exit 0
  }

  if ($Action -eq 'Disable') {
    $removed = $false
    if (Test-Path -LiteralPath $configPath -PathType Leaf) {
      $resolved = (Resolve-Path -LiteralPath $configPath).Path
      $allowedDir = (Join-Path $env:APPDATA 'RenameHub')
      $resolvedAllowed = [IO.Path]::GetFullPath($allowedDir)
      $isCustom = [bool]$ConfigPath
      if ((-not $isCustom) -and (-not $resolved.StartsWith($resolvedAllowed, [System.StringComparison]::OrdinalIgnoreCase))) {
        throw ('Refusing to remove config outside ' + $resolvedAllowed + ': ' + $resolved)
      }
      Remove-Item -LiteralPath $resolved -Force
      $removed = $true
    }
    $configInfo = Read-LanConfig -Path $configPath
    $state = Get-EffectiveState -Path $configPath -ConfigInfo $configInfo

    # Also disable the Hub's persisted opt-in so the next start (with or
    # without the desktop config) stays loopback. A stale control token is only
    # removed when no Hub is running (a running LAN Hub needs it to disable).
    Write-HubLanConfig -HubDataDir $hubDataDir -Enabled $false -BindAddressValue ''
    if ($null -eq $hubBefore) {
      $staleControl = Join-Path $hubDataDir 'lan-control.token'
      if (Test-Path -LiteralPath $staleControl -PathType Leaf) {
        Remove-Item -LiteralPath $staleControl -Force -ErrorAction SilentlyContinue
      }
    }

    $apply = $null
    if (-not $NoApply) {
      if ($null -eq $hubBefore) {
        $apply = [pscustomobject]@{ status = 'not-running'; message = 'Hub is not reachable on 127.0.0.1; the default OFF state applies on next start.' }
      } elseif ($hubBefore.mode -ne 'lan') {
        $apply = [pscustomobject]@{ status = 'already-loopback'; message = 'Hub is already listening on loopback only.' }
      } else {
        $controlToken = Get-LocalControlToken -HubDataDir $hubDataDir
        if (-not $controlToken) {
          $apply = [pscustomobject]@{ status = 'needs-restart'; message = 'No local control token in ' + $hubDataDir + '; restart the desktop app or disable from the Settings page.' }
        } else {
          $response = Invoke-HubRequest -Url ("http://" + $hubHost + ":" + $Port + "/api/v1/lan/disable") -Method 'POST' -Headers @{ 'X-RH-Local-Control' = $controlToken } -Body '{}'
          if ($response.Ok) {
            $modeBack = $false
            for ($attempt = 0; $attempt -lt 25; $attempt++) {
              Start-Sleep -Milliseconds 200
              $probe = Get-HubStatus -HubPort $Port -HubHost '127.0.0.1'
              if ($probe -and $probe.mode -eq 'loopback') { $modeBack = $true; break }
            }
            $apply = [pscustomobject]@{ status = $(if ($modeBack) { 'applied' } else { 'requested' }); message = $(if ($modeBack) { 'Non-loopback listener stopped; Hub is back on 127.0.0.1.' } else { 'Disable accepted; rebinding to loopback is in progress.' }) }
          } else {
            $apply = [pscustomobject]@{ status = 'failed'; message = ('Hub rejected disable (HTTP ' + $response.Status + ').') }
          }
        }
      }
    } else {
      $apply = [pscustomobject]@{ status = 'config-only'; message = '-NoApply was set; the Hub was not contacted.' }
    }

    $message = $(if ($removed) { 'LAN access config removed; the default OFF state is restored.' } else { 'LAN access config was already absent; default OFF state is active.' })
    if ($state.EnvOverride) {
      $message = $message + ' Environment variables are still set and take precedence; unset RENAMEHUB_LAN_ACCESS/RENAMEHUB_LAN_CONFIRM/RENAMEHUB_LAN_BIND for the desktop process to restore the default.'
    }
    $hubAfter = (Resolve-HubHost -HubPort $Port -HubDataDir $hubDataDir).Status
    Write-Result -State $state -ActionName 'Disable' -Message $message -Hub $hubAfter -Apply $apply
    exit 0
  }

  if ($Action -eq 'Enable') {
    if (-not $ConfirmLanExposure) {
      Write-Host 'ERROR: Enable requires -ConfirmLanExposure. Default stays OFF.' -ForegroundColor Red
      Write-Host 'Example: .\scripts\toggle-lan-access.ps1 -Action Enable -BindAddress 0.0.0.0 -ConfirmLanExposure'
      exit 2
    }
    $candidate = ([string]$BindAddress).Trim()
    if (-not $candidate) {
      Write-Host 'ERROR: -BindAddress is required for Enable (for example 0.0.0.0 or a LAN IPv4 address).' -ForegroundColor Red
      exit 2
    }
    if (Test-IsLoopbackHost -HostValue $candidate) {
      Write-Host ('ERROR: -BindAddress ' + $candidate + ' is a loopback address. The default OFF mode already binds 127.0.0.1; nothing to enable.') -ForegroundColor Red
      exit 2
    }
    if (-not (Test-IsLanBindAddress -Value $candidate)) {
      Write-Host ('ERROR: -BindAddress must be a non-loopback IPv4 address such as 0.0.0.0 or 192.168.1.10 (got: ' + $candidate + ').') -ForegroundColor Red
      exit 2
    }
    if ($candidate -eq '0.0.0.0') {
      Write-WarningBlock -BindAddressValue ($candidate + ' (all network interfaces)')
    } else {
      Write-WarningBlock -BindAddressValue $candidate
    }
    if (-not $Force) {
      if ($Json) {
        Write-Host 'ERROR: -Json with Enable requires -Force (interactive confirmation is not available in JSON mode).' -ForegroundColor Red
        exit 2
      }
      $answer = Read-Host ('Type "' + $requiredConfirmPhrase + '" to continue, anything else aborts')
      if (([string]$answer).Trim() -ne $requiredConfirmPhrase) {
        Write-Host 'Aborted: confirmation phrase did not match; nothing was changed.' -ForegroundColor Yellow
        exit 1
      }
    }
    $directory = Split-Path -Parent $configPath
    if ($directory -and -not (Test-Path -LiteralPath $directory -PathType Container)) {
      New-Item -ItemType Directory -Force -Path $directory | Out-Null
    }
    $payload = [ordered]@{
      schema = $schemaVersion
      enabled = $true
      confirmed = $true
      bindAddress = $candidate
      requireAuthentication = $true
      httpsRecommended = $true
      updatedAt = (Get-Date).ToString('o')
      updatedBy = [string]$env:USERNAME
      note = 'Explicit LAN access opt-in. Default is OFF. Hub binds a non-loopback IPv4 address, removes the page token and requires login; HTTP only, use a firewall and a TLS reverse proxy on untrusted networks.'
    }
    $jsonText = $payload | ConvertTo-Json -Depth 5
    [IO.File]::WriteAllText($configPath, ($jsonText + "`n"), (New-Object System.Text.UTF8Encoding($false)))
    $configInfo = Read-LanConfig -Path $configPath
    $state = Get-EffectiveState -Path $configPath -ConfigInfo $configInfo

    # Persist the opt-in in the Hub data dir too, so a direct Hub/desktop start
    # without the desktop config also enables LAN. When the Hub is already in
    # LAN mode keep its current persisted bind; a rejected request rolls both
    # configs back below.
    if (-not ($hubBefore -and $hubBefore.mode -eq 'lan')) {
      Write-HubLanConfig -HubDataDir $hubDataDir -Enabled $true -BindAddressValue $candidate
    }

    $apply = $null
    $credentials = $null
    $rollback = $false
    if ($NoApply) {
      $apply = [pscustomobject]@{ status = 'config-only'; message = '-NoApply was set; the Hub was not contacted.' }
    } elseif ($null -eq $hubBefore) {
      $apply = [pscustomobject]@{ status = 'not-running'; message = 'Hub is not reachable on 127.0.0.1; the opt-in takes effect when the desktop app or Hub starts.' }
    } elseif ($hubBefore.mode -eq 'lan') {
      $apply = [pscustomobject]@{ status = 'already-lan'; message = ('Hub is already in LAN mode (bind ' + $hubBefore.bind_address + '). Restart it if the requested bind address differs.') }
    } else {
      $token = Get-LoopbackPageToken -HubPort $Port
      if (-not $token) {
        $apply = [pscustomobject]@{ status = 'needs-restart'; message = 'Could not read the loopback page token; restart the desktop app or enable from the Settings page.' }
      } else {
        $body = (@{ confirm = $requiredConfirmPhrase; bind_address = $candidate } | ConvertTo-Json -Compress)
        $response = Invoke-HubRequest -Url ("http://127.0.0.1:" + $Port + "/api/v1/lan/enable") -Method 'POST' -Headers @{ 'X-RH-Token' = $token } -Body $body
        if ($response.Ok) {
          $modeLan = $false
          $probeHost = $(if ($candidate -eq '0.0.0.0') { '127.0.0.1' } else { $candidate })
          for ($attempt = 0; $attempt -lt 25; $attempt++) {
            Start-Sleep -Milliseconds 200
            $probe = Get-HubStatus -HubPort $Port -HubHost $probeHost
            if ($probe -and $probe.mode -eq 'lan') { $modeLan = $true; break }
          }
          if ($response.Json -and $response.Json.data -and $response.Json.data.credentials) {
            $credentials = [pscustomobject]@{
              username = [string]$response.Json.data.credentials.username
              password = [string]$response.Json.data.credentials.password
              onceFile = Join-Path $hubDataDir 'lan-credentials-once.txt'
            }
          }
          $apply = [pscustomobject]@{ status = $(if ($modeLan) { 'applied' } else { 'requested' }); message = $(if ($modeLan) { 'Hub switched to LAN mode; login is required.' } else { 'Enable accepted; Hub is rebinding to LAN.' }) }
        } else {
          $reason = ''
          if ($response.Json -and $response.Json.code) { $reason = [string]$response.Json.code }
          if ($response.Status -eq 422 -or $response.Status -eq 500) {
            $rollback = $true
            $apply = [pscustomobject]@{ status = 'rejected'; message = ('Hub rejected the enable request (HTTP ' + $response.Status + ' ' + $reason + '); config rolled back.' + $(if ($response.Json -and $response.Json.message) { ' ' + [string]$response.Json.message } else { '' })) }
          } else {
            $apply = [pscustomobject]@{ status = 'failed'; message = ('Hub rejected the enable request (HTTP ' + $response.Status + ' ' + $reason + ').') }
          }
        }
      }
    }
    if ($rollback) {
      if (Test-Path -LiteralPath $configPath -PathType Leaf) {
        Remove-Item -LiteralPath $configPath -Force -ErrorAction SilentlyContinue
      }
      Write-HubLanConfig -HubDataDir $hubDataDir -Enabled $false -BindAddressValue ''
      $configInfo = Read-LanConfig -Path $configPath
      $state = Get-EffectiveState -Path $configPath -ConfigInfo $configInfo
    }

    if ($credentials -and -not $Force -and -not $Json) {
      Write-Host ''
      Write-Host 'ONE-TIME LAN CREDENTIALS (shown only once; save them now):' -ForegroundColor Yellow
      Write-Host ('  Username: ' + $credentials.username)
      Write-Host ('  Password: ' + $credentials.password)
      Write-Host ('  Also written to: ' + $credentials.onceFile + ' (deleted after the first successful login)')
    } elseif ($credentials -and -not $Json) {
      Write-Host ('One-time credentials written to: ' + $credentials.onceFile + ' (deleted after the first successful login).')
    }

    $message = 'LAN access opt-in written.'
    if ($apply -and $apply.status -eq 'applied') {
      $message = 'LAN access enabled immediately on ' + $candidate + '; login is required and LAN traffic is HTTP only.'
    } elseif ($apply -and $apply.status -eq 'rejected') {
      $message = 'LAN access was not enabled; the Hub rejected the request and the config was rolled back.'
    } elseif ($apply) {
      $message = 'LAN access opt-in written (' + $apply.status + '). Restart the desktop app for it to take effect if the Hub was not updated immediately.'
    }
    $hubAfter = (Resolve-HubHost -HubPort $Port -HubDataDir $hubDataDir).Status
    $applyForOutput = $apply
    if ($credentials) {
      $applyForOutput = [pscustomobject]@{
        status = $apply.status
        message = $apply.message
        credentialsGenerated = $true
        credentialsOnceFile = $credentials.onceFile
      }
    }
    Write-Result -State $state -ActionName 'Enable' -Message $message -Hub $hubAfter -Apply $applyForOutput
    exit 0
  }
} catch {
  Write-Host ('ERROR: ' + $_.Exception.Message) -ForegroundColor Red
  exit 1
}

Write-Host 'ERROR: Unknown action.' -ForegroundColor Red
exit 2
