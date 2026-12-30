<#
.SYNOPSIS
  Manages the explicit, default-off LAN access switch for the RenameHub desktop
  app's Local Hub.

.DESCRIPTION
  Default state is OFF: the desktop app launches rh-hub.exe with --host 127.0.0.1
  and the Hub stays loopback-only. This script never changes the firewall, never
  starts or stops the Hub, and never writes registry keys.

  The switch is a per-user JSON file consumed by apps/desktop/src/main.js:
      %APPDATA%\RenameHub\lan-access.json
  (override with -ConfigPath; if the desktop app uses RENAMEHUB_USER_DATA, point
  -ConfigPath at <userData>\lan-access.json).

  Enable requires:
    * -BindAddress <non-loopback IPv4>  (for example 0.0.0.0 or a LAN address)
    * -ConfirmLanExposure               (explicit opt-in switch)
    * typing ENABLE LAN ACCESS at the prompt, unless -Force is also passed
  The written config always sets requireAuthentication=true and
  httpsRecommended=true. A config with requireAuthentication=false is rejected
  by the desktop app.

  Important current limitation: rh-hub.exe in this build accepts loopback hosts
  only (127.0.0.1, localhost, ::1) and exits with code 2 for any other --host.
  Enabling LAN access therefore writes the opt-in configuration, but the
  desktop app will log a warning, fall back to 127.0.0.1 and record the fallback
  in lan-access-state.json until the Hub layer implements authenticated,
  HTTPS-capable non-loopback binding. See packaging\windows\LAN-ACCESS.md.

  Environment overrides (take precedence over the config file):
    RENAMEHUB_LAN_ACCESS=1|0
    RENAMEHUB_LAN_CONFIRM=1
    RENAMEHUB_LAN_BIND=0.0.0.0

  Examples:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Enable -BindAddress 0.0.0.0 -ConfirmLanExposure
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Enable -BindAddress 0.0.0.0 -ConfirmLanExposure -Force
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Disable

.NOTES
  ASCII-only so Windows PowerShell 5.1 reads it consistently on any code page.
#>
[CmdletBinding()]
param(
  [ValidateSet('Status', 'Enable', 'Disable')]
  [string]$Action = 'Status',
  [string]$BindAddress = '',
  [string]$ConfigPath = '',
  [switch]$ConfirmLanExposure,
  [switch]$Force,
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

function Write-WarningBlock {
  param([string]$BindAddressValue)
  Write-Host ''
  Write-Host 'WARNING: LAN ACCESS IS AN EXPLICIT, HIGH-RISK OPT-IN' -ForegroundColor Yellow
  Write-Host '  * Default is OFF; the Local Hub only listens on 127.0.0.1.'
  Write-Host ('  * Enabling would request binding to ' + $BindAddressValue + ', exposing the Local Hub to the network.')
  Write-Host '  * The Local Hub has NO HTTPS and NO user login; its per-session token is embedded in the page HTML.'
  Write-Host '  * Only enable on a trusted network, behind a firewall and a TLS reverse proxy, and only after the Hub layer adds authentication/HTTPS.'
  Write-Host '  * The current rh-hub.exe build accepts loopback hosts only; the desktop app will fall back to 127.0.0.1 and log a warning until Hub-layer support lands.'
  Write-Host '  * Keep the machine firewall closed for this port unless you explicitly intend to expose it.'
  Write-Host ''
}

function Write-Result {
  param([object]$State, [string]$ActionName, [string]$Message)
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
      hubLayerNote = 'Current rh-hub.exe accepts loopback hosts only; desktop falls back to 127.0.0.1 and records the fallback in lan-access-state.json.'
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
  Write-Host ('Effective     : ' + $(if ($State.Enabled) { 'LAN requested; effective host=' + $State.EffectiveHost } else { 'OFF; effective host=' + $State.EffectiveHost }))
  Write-Host ('Reason        : ' + $State.Reason)
  if ($State.ConfigError) {
    Write-Host ('Config issue  : ' + $State.ConfigError)
  }
  if ($State.EnvOverride) {
    Write-Host ('Env override  : RENAMEHUB_LAN_ACCESS=' + $State.EnvAccess + ' RENAMEHUB_LAN_CONFIRM=' + $State.EnvConfirm + ' RENAMEHUB_LAN_BIND=' + $State.EnvBind)
  }
  if ($State.Enabled) {
    Write-Host 'NOTE: The current rh-hub.exe accepts loopback hosts only; the desktop app will fall back to 127.0.0.1 and log the fallback.'
  }
}

$configPath = Get-ConfigPath -Requested $ConfigPath
$configInfo = Read-LanConfig -Path $configPath
$state = Get-EffectiveState -Path $configPath -ConfigInfo $configInfo

try {
  if ($Action -eq 'Status') {
    Write-Result -State $state -ActionName 'Status' -Message 'Read-only status; nothing was changed.'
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
    $message = $(if ($removed) { 'LAN access config removed; the default OFF state is restored.' } else { 'LAN access config was already absent; default OFF state is active.' })
    if ($state.EnvOverride) {
      $message = $message + ' Environment variables are still set and take precedence; unset RENAMEHUB_LAN_ACCESS/RENAMEHUB_LAN_CONFIRM/RENAMEHUB_LAN_BIND for the desktop process to restore the default.'
    }
    Write-Result -State $state -ActionName 'Disable' -Message $message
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
      note = 'Explicit LAN access opt-in. Default is OFF. Current rh-hub.exe accepts loopback hosts only; desktop falls back to 127.0.0.1 and records the fallback until Hub-layer LAN support is implemented.'
    }
    $jsonText = $payload | ConvertTo-Json -Depth 5
    [IO.File]::WriteAllText($configPath, ($jsonText + "`n"), (New-Object System.Text.UTF8Encoding($false)))
    $configInfo = Read-LanConfig -Path $configPath
    $state = Get-EffectiveState -Path $configPath -ConfigInfo $configInfo
    $message = 'LAN access opt-in written. Restart the RenameHub desktop app for it to take effect; current rh-hub.exe will refuse non-loopback binding and the desktop will fall back to 127.0.0.1 with a warning.'
    Write-Result -State $state -ActionName 'Enable' -Message $message
    exit 0
  }
} catch {
  Write-Host ('ERROR: ' + $_.Exception.Message) -ForegroundColor Red
  exit 1
}

Write-Host 'ERROR: Unknown action.' -ForegroundColor Red
exit 2
