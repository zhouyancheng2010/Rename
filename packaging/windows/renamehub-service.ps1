<#
.SYNOPSIS
  Registers or removes the RenameHub Windows service and the classic Explorer
  context menu for an installed or portable RenameHub directory.

.DESCRIPTION
  The NSIS installer and the MSI package register these components automatically.
  Portable / ZIP builds do NOT register anything by default. Use this script from
  the extracted directory when you explicitly want to enable them:

    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\renamehub-service.ps1 -Action Status
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\renamehub-service.ps1 -Action RegisterContextMenu -Scope User
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\renamehub-service.ps1 -Action RegisterAll      (elevated)
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\renamehub-service.ps1 -Action UnregisterAll   (elevated)

  RegisterAll / UnregisterAll and RegisterService / UnregisterService require an
  elevated PowerShell window (UAC). RegisterContextMenu -Scope User works without
  elevation and only affects the current user.

  This script is intentionally ASCII-only so Windows PowerShell 5.1 reads it
  consistently on any system code page. The Explorer verb title is built from
  Unicode code points to match the title written by RenameHubShellExt.dll.
#>
[CmdletBinding()]
param(
  [ValidateSet('Status', 'RegisterService', 'UnregisterService', 'RegisterContextMenu', 'UnregisterContextMenu', 'StopProcesses', 'RegisterAll', 'UnregisterAll')]
  [string]$Action = 'Status',
  [string]$InstallDir = '',
  [ValidateSet('Machine', 'User')]
  [string]$Scope = 'User'
)

$ErrorActionPreference = 'Stop'

$ServiceName = 'RenameHubAgent'
$ServiceRegistryKey = 'Software\RenameHubAgent'
$AppRegistryKey = 'Software\RenameHub'
$Clsid = '{6F1D2A3B-4C5E-4A7B-9D8C-1E2F3A4B5C6D}'
$ShellExtTitle = 'RenameHub Shell Extension'
# "Use RenameHub to rename" in Simplified Chinese: U+4F7F U+7528 " RenameHub " U+91CD U+547D U+540D
$VerbTitle = ([string][char]0x4F7F) + ([string][char]0x7528) + ' RenameHub ' + ([string][char]0x91CD) + ([string][char]0x547D) + ([string][char]0x540D)

function Write-Info {
  param([string]$Message)
  Write-Host $Message
}

function Write-Failure {
  param([string]$Message)
  Write-Host ('ERROR: ' + $Message) -ForegroundColor Red
}

function Test-IsAdministrator {
  $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
  $principal = New-Object Security.Principal.WindowsPrincipal($identity)
  return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Assert-Administrator {
  param([string]$ActionName)
  if (-not (Test-IsAdministrator)) {
    Write-Failure ("'" + $ActionName + "' requires administrator privileges. Open PowerShell with 'Run as administrator' and run the script again.")
    exit 5
  }
}

function Resolve-InstallDirectory {
  param([string]$Requested)
  $directory = $Requested
  if (-not $directory) {
    $scriptDirectory = $PSScriptRoot
    if (-not $scriptDirectory) {
      $scriptDirectory = Split-Path -Parent $MyInvocation.MyCommand.Path
    }
    $directory = Split-Path -Parent $scriptDirectory
  }
  if (-not (Test-Path -LiteralPath $directory -PathType Container)) {
    throw ("Install directory was not found: " + $directory)
  }
  return (Resolve-Path -LiteralPath $directory).Path
}

function Get-RegistryBaseKey {
  param([string]$Hive)
  $view = [Microsoft.Win32.RegistryView]::Registry64
  if ($Hive -eq 'HKLM') {
    return [Microsoft.Win32.RegistryKey]::OpenBaseKey([Microsoft.Win32.RegistryHive]::LocalMachine, $view)
  }
  return [Microsoft.Win32.RegistryKey]::OpenBaseKey([Microsoft.Win32.RegistryHive]::CurrentUser, $view)
}

function Set-RegistryString {
  param(
    [string]$Hive,
    [string]$SubKey,
    [string]$Name,
    [string]$Value
  )
  $base = Get-RegistryBaseKey -Hive $Hive
  try {
    $key = $base.CreateSubKey($SubKey)
    if ($null -eq $key) {
      throw ("Could not create registry key " + $Hive + "\" + $SubKey)
    }
    try {
      $kind = [Microsoft.Win32.RegistryValueKind]::String
      if ([string]::IsNullOrEmpty($Name)) {
        $key.SetValue('', $Value, $kind)
      } else {
        $key.SetValue($Name, $Value, $kind)
      }
    } finally {
      $key.Close()
    }
  } finally {
    $base.Close()
  }
}

function Get-RegistryString {
  param(
    [string]$Hive,
    [string]$SubKey,
    [string]$Name
  )
  $base = Get-RegistryBaseKey -Hive $Hive
  try {
    $key = $base.OpenSubKey($SubKey)
    if ($null -eq $key) {
      return $null
    }
    try {
      $value = $key.GetValue($Name, $null)
      if ($null -eq $value) {
        return $null
      }
      return [string]$value
    } finally {
      $key.Close()
    }
  } finally {
    $base.Close()
  }
}

function Remove-RegistryTree {
  param(
    [string]$Hive,
    [string]$SubKey
  )
  $base = Get-RegistryBaseKey -Hive $Hive
  try {
    $base.DeleteSubKeyTree($SubKey, $false)
  } catch {
    # Missing keys are expected during uninstall; ignore.
  } finally {
    $base.Close()
  }
}

function Remove-RegistryValue {
  param(
    [string]$Hive,
    [string]$SubKey,
    [string]$Name
  )
  $base = Get-RegistryBaseKey -Hive $Hive
  try {
    $key = $base.OpenSubKey($SubKey, $true)
    if ($null -ne $key) {
      try {
        $key.DeleteValue($Name, $false)
      } finally {
        $key.Close()
      }
    }
  } catch {
    # Missing values are expected during uninstall; ignore.
  } finally {
    $base.Close()
  }
}

function Get-ServiceState {
  $service = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
  if ($null -eq $service) {
    return $null
  }
  return $service.Status.ToString()
}

function Invoke-RhService {
  param([string[]]$Arguments)
  $output = & $ServiceExe @Arguments 2>&1 | Out-String
  $code = $LASTEXITCODE
  if ($output) {
    Write-Info $output.TrimEnd()
  }
  return $code
}

function Assert-ServiceFiles {
  if (-not (Test-Path -LiteralPath $ServiceExe -PathType Leaf)) {
    throw ("rh-service.exe was not found: " + $ServiceExe)
  }
  if (-not (Test-Path -LiteralPath $HubExe -PathType Leaf)) {
    throw ("rh-hub.exe was not found: " + $HubExe)
  }
  if (-not (Test-Path -LiteralPath (Join-Path $WebRoot 'index.html') -PathType Leaf)) {
    throw ("web assets were not found: " + $WebRoot)
  }
}

function Register-RenameHubService {
  Assert-ServiceFiles
  $code = Invoke-RhService @('install', '--hub', $HubExe, '--web-root', $WebRoot)
  if ($code -ne 0) {
    throw ("rh-service.exe install failed with exit code " + $code)
  }
  Set-RegistryString -Hive 'HKLM' -SubKey $AppRegistryKey -Name 'InstallDir' -Value $InstallDir
  Set-RegistryString -Hive 'HKLM' -SubKey $AppRegistryKey -Name 'AppPath' -Value $AppExe
  Set-RegistryString -Hive 'HKCU' -SubKey $AppRegistryKey -Name 'AppPath' -Value $AppExe
  Write-Info 'RenameHubAgent service registered.'
}

function Unregister-RenameHubService {
  $code = 1
  if (Test-Path -LiteralPath $ServiceExe -PathType Leaf) {
    $code = Invoke-RhService @('uninstall')
  }
  if ($code -ne 0) {
    & sc.exe stop $ServiceName | Out-Null
    Start-Sleep -Milliseconds 1500
    & sc.exe delete $ServiceName | Out-Null
  }
  Remove-RegistryTree -Hive 'HKLM' -SubKey $ServiceRegistryKey
  $state = Get-ServiceState
  $attempt = 0
  while (($null -ne $state) -and ($attempt -lt 20)) {
    Start-Sleep -Milliseconds 500
    $state = Get-ServiceState
    $attempt++
  }
  if ($null -ne $state) {
    throw ("RenameHubAgent service still exists after uninstall (state: " + $state + ").")
  }
  Write-Info 'RenameHubAgent service removed.'
}

function Set-ContextMenuRegistry {
  param(
    [string]$Hive,
    [string]$DllPath,
    [string]$AppPath
  )
  $clsidKey = 'Software\Classes\CLSID\' + $Clsid
  Set-RegistryString -Hive $Hive -SubKey $clsidKey -Name '' -Value $ShellExtTitle
  Set-RegistryString -Hive $Hive -SubKey ($clsidKey + '\InprocServer32') -Name '' -Value $DllPath
  Set-RegistryString -Hive $Hive -SubKey ($clsidKey + '\InprocServer32') -Name 'ThreadingModel' -Value 'Apartment'
  $verbs = @(
    'Software\Classes\*\shell\RenameHub',
    'Software\Classes\Directory\shell\RenameHub',
    'Software\Classes\Directory\Background\shell\RenameHub',
    'Software\Classes\Drive\shell\RenameHub'
  )
  foreach ($verb in $verbs) {
    Set-RegistryString -Hive $Hive -SubKey $verb -Name '' -Value $VerbTitle
    Set-RegistryString -Hive $Hive -SubKey $verb -Name 'MUIVerb' -Value $VerbTitle
    Set-RegistryString -Hive $Hive -SubKey $verb -Name 'ExplorerCommandHandler' -Value $Clsid
    Set-RegistryString -Hive $Hive -SubKey $verb -Name 'MultiSelectModel' -Value 'Player'
  }
  Set-RegistryString -Hive $Hive -SubKey $AppRegistryKey -Name 'AppPath' -Value $AppPath
  Set-RegistryString -Hive $Hive -SubKey $AppRegistryKey -Name 'InstallDir' -Value $InstallDir
}

function Clear-ContextMenuRegistry {
  param([string]$Hive)
  Remove-RegistryTree -Hive $Hive -SubKey ('Software\Classes\CLSID\' + $Clsid)
  Remove-RegistryTree -Hive $Hive -SubKey 'Software\Classes\*\shell\RenameHub'
  Remove-RegistryTree -Hive $Hive -SubKey 'Software\Classes\Directory\shell\RenameHub'
  Remove-RegistryTree -Hive $Hive -SubKey 'Software\Classes\Directory\Background\shell\RenameHub'
  Remove-RegistryTree -Hive $Hive -SubKey 'Software\Classes\Drive\shell\RenameHub'
  Remove-RegistryValue -Hive $Hive -SubKey $AppRegistryKey -Name 'AppPath'
  Remove-RegistryValue -Hive $Hive -SubKey $AppRegistryKey -Name 'InstallDir'
}

function Register-ContextMenuForScope {
  param([string]$TargetScope)
  if (-not (Test-Path -LiteralPath $ShellDll -PathType Leaf)) {
    throw ("RenameHubShellExt.dll was not found: " + $ShellDll)
  }
  if (-not (Test-Path -LiteralPath $AppExe -PathType Leaf)) {
    throw ("RenameHub.exe was not found: " + $AppExe)
  }
  if ($TargetScope -eq 'Machine') {
    Assert-Administrator 'RegisterContextMenu -Scope Machine'
    Set-ContextMenuRegistry -Hive 'HKLM' -DllPath $ShellDll -AppPath $AppExe
    # The shell extension reads HKCU AppPath first; set it for the current user too.
    Set-RegistryString -Hive 'HKCU' -SubKey $AppRegistryKey -Name 'AppPath' -Value $AppExe
    Write-Info 'Machine-wide Explorer context menu registered (HKLM).'
  } else {
    Set-ContextMenuRegistry -Hive 'HKCU' -DllPath $ShellDll -AppPath $AppExe
    Write-Info 'Per-user Explorer context menu registered (HKCU).'
  }
}

function Unregister-ContextMenuForScope {
  param([string]$TargetScope)
  if ($TargetScope -eq 'Machine') {
    Assert-Administrator 'UnregisterContextMenu -Scope Machine'
    Clear-ContextMenuRegistry -Hive 'HKLM'
    # Clean stale per-user registration left by earlier manual regsvr32 runs.
    Clear-ContextMenuRegistry -Hive 'HKCU'
    Write-Info 'Machine-wide Explorer context menu removed (HKLM/HKCU).'
  } else {
    Clear-ContextMenuRegistry -Hive 'HKCU'
    Write-Info 'Per-user Explorer context menu removed (HKCU).'
  }
}

function Stop-RenameHubProcesses {
  $root = $InstallDir.TrimEnd('\') + '\'
  $names = @('RenameHub.exe', 'rh-hub.exe')
  $stopped = @()
  $processes = $null
  try {
    $processes = Get-CimInstance -ClassName Win32_Process -ErrorAction Stop
  } catch {
    $processes = Get-WmiObject -Class Win32_Process
  }
  foreach ($process in $processes) {
    if ($names -notcontains $process.Name) {
      continue
    }
    $path = $process.ExecutablePath
    if (-not $path) {
      continue
    }
    if (-not $path.StartsWith($root, [System.StringComparison]::OrdinalIgnoreCase)) {
      continue
    }
    try {
      Stop-Process -Id $process.ProcessId -Force -ErrorAction Stop
      $stopped += ($process.Name + ' (PID ' + $process.ProcessId + ')')
    } catch {
      Write-Info ('WARNING: could not stop ' + $process.Name + ' (PID ' + $process.ProcessId + '): ' + $_.Exception.Message)
    }
  }
  if ($stopped.Count -gt 0) {
    Write-Info ('Stopped processes: ' + ($stopped -join ', '))
  } else {
    Write-Info ('No RenameHub processes were running from ' + $InstallDir + '.')
  }
}

function Show-Status {
  Write-Info ('Install directory: ' + $InstallDir)
  $files = [ordered]@{
    'RenameHub.exe' = $AppExe
    'rh-service.exe' = $ServiceExe
    'RenameHubShellExt.dll' = $ShellDll
    'resources\hub\rh-hub.exe' = $HubExe
    'resources\hub\web\index.html' = (Join-Path $WebRoot 'index.html')
    'scripts\renamehub-service.ps1' = (Join-Path $InstallDir 'scripts\renamehub-service.ps1')
  }
  foreach ($label in $files.Keys) {
    $present = Test-Path -LiteralPath $files[$label] -PathType Leaf
    Write-Info ('  ' + $label + ': ' + $(if ($present) { 'present' } else { 'MISSING' }))
  }

  $state = Get-ServiceState
  if ($null -eq $state) {
    Write-Info 'Service RenameHubAgent: not installed'
  } else {
    Write-Info ('Service RenameHubAgent: ' + $state)
  }
  $hubExeSetting = Get-RegistryString -Hive 'HKLM' -SubKey $ServiceRegistryKey -Name 'HubExe'
  $webRootSetting = Get-RegistryString -Hive 'HKLM' -SubKey $ServiceRegistryKey -Name 'WebRoot'
  if ($hubExeSetting) {
    $hubPresent = Test-Path -LiteralPath $hubExeSetting -PathType Leaf
    Write-Info ('Service HubExe: ' + $hubExeSetting + $(if ($hubPresent) { '' } else { ' (MISSING - service path is stale; re-register or move the folder back)' }))
  } else {
    Write-Info 'Service HubExe: not configured'
  }
  if ($webRootSetting) {
    $webPresent = Test-Path -LiteralPath (Join-Path $webRootSetting 'index.html') -PathType Leaf
    Write-Info ('Service WebRoot: ' + $webRootSetting + $(if ($webPresent) { '' } else { ' (MISSING - service path is stale)' }))
  } else {
    Write-Info 'Service WebRoot: not configured'
  }

  foreach ($hive in @('HKLM', 'HKCU')) {
    $appPath = Get-RegistryString -Hive $hive -SubKey $AppRegistryKey -Name 'AppPath'
    Write-Info ($hive + ' AppPath: ' + $(if ($appPath) { $appPath } else { '(not set)' }))
    $clsidPresent = $null -ne (Get-RegistryString -Hive $hive -SubKey ('Software\Classes\CLSID\' + $Clsid) -Name '')
    Write-Info ($hive + ' context menu CLSID: ' + $(if ($clsidPresent) { 'registered' } else { 'not registered' }))
  }

  $running = @()
  try {
    $processes = Get-CimInstance -ClassName Win32_Process -ErrorAction Stop
    foreach ($process in $processes) {
      if ($process.Name -in @('RenameHub.exe', 'rh-hub.exe', 'rh-service.exe') -and $process.ExecutablePath) {
        if ($process.ExecutablePath.StartsWith(($InstallDir.TrimEnd('\') + '\'), [System.StringComparison]::OrdinalIgnoreCase)) {
          $running += ($process.Name + ' (PID ' + $process.ProcessId + ')')
        }
      }
    }
  } catch {
    # Process enumeration is best effort.
  }
  if ($running.Count -gt 0) {
    Write-Info ('Running processes from install directory: ' + ($running -join ', '))
  } else {
    Write-Info 'Running processes from install directory: none'
  }
}

try {
  $InstallDir = Resolve-InstallDirectory -Requested $InstallDir
  $ServiceExe = Join-Path $InstallDir 'rh-service.exe'
  $ShellDll = Join-Path $InstallDir 'RenameHubShellExt.dll'
  $AppExe = Join-Path $InstallDir 'RenameHub.exe'
  $HubExe = Join-Path $InstallDir 'resources\hub\rh-hub.exe'
  $WebRoot = Join-Path $InstallDir 'resources\hub\web'

  switch ($Action) {
    'Status' {
      Show-Status
    }
    'StopProcesses' {
      Stop-RenameHubProcesses
    }
    'RegisterService' {
      Assert-Administrator 'RegisterService'
      Register-RenameHubService
    }
    'UnregisterService' {
      Assert-Administrator 'UnregisterService'
      Unregister-RenameHubService
    }
    'RegisterContextMenu' {
      Register-ContextMenuForScope -TargetScope $Scope
    }
    'UnregisterContextMenu' {
      Unregister-ContextMenuForScope -TargetScope $Scope
    }
    'RegisterAll' {
      Assert-Administrator 'RegisterAll'
      Register-RenameHubService
      Register-ContextMenuForScope -TargetScope 'Machine'
      Write-Info 'All RenameHub integrations registered.'
    }
    'UnregisterAll' {
      Assert-Administrator 'UnregisterAll'
      $failures = @()
      try {
        Unregister-RenameHubService
      } catch {
        $failures += $_.Exception.Message
      }
      try {
        Stop-RenameHubProcesses
      } catch {
        $failures += $_.Exception.Message
      }
      try {
        Unregister-ContextMenuForScope -TargetScope 'Machine'
      } catch {
        $failures += $_.Exception.Message
      }
      Write-Info 'All RenameHub integrations removed. User data directories were preserved.'
      Write-Info '  %APPDATA%\RenameHub'
      Write-Info '  %LOCALAPPDATA%\RenameHub\data'
      Write-Info '  C:\ProgramData\RenameHub\service (service logs)'
      if ($failures.Count -gt 0) {
        throw ('Cleanup completed with errors: ' + ($failures -join '; '))
      }
    }
    default {
      throw ('Unknown action: ' + $Action)
    }
  }
} catch {
  Write-Failure $_.Exception.Message
  exit 1
}

exit 0
