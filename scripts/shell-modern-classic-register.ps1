<#
.SYNOPSIS
  Registers or removes the classic Explorer context menu verbs for
  RenameHubShellExt.dll (HKCU or HKLM).

.DESCRIPTION
  This is a reference/test helper for the classic registry menu. The shipped
  installers write the same layout (see packaging/windows/installer.nsi and
  renamehub.wxs); DllRegisterServer/DllUnregisterServer in the DLL also write
  the per-user layout.

  It registers the CLSID InprocServer32 and four verb keys:
    Software\Classes\*\shell\<VerbName>
    Software\Classes\Directory\shell\<VerbName>
    Software\Classes\Drive\shell\<VerbName>
    Software\Classes\Directory\Background\shell\<VerbName>
  each with ExplorerCommandHandler, MUIVerb and MultiSelectModel=Player.

  For isolated tests use -Scope User with a temporary -VerbName (for example
  RenameHubTest) and a build of the DLL. HKCU takes precedence over HKLM, so the
  temporary verb is visible to Explorer while the machine installation in HKLM
  is left untouched. Always run -Action Unregister afterwards to remove the
  temporary keys (including the HKCU CLSID override).

  Registry writes use Microsoft.Win32.Registry directly so the literal "*"
  class key is never interpreted as a PowerShell provider wildcard (the
  provider cmdlets can enumerate every class and stall on HKCU:\Software\Classes\*).

  ASCII-only so Windows PowerShell 5.1 reads it consistently on any code page.
  The default title/tooltip are ASCII; pass -Title/-Tooltip for localized text
  or use DllRegisterServer/installer registration for the Chinese defaults.

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-classic-register.ps1 -Action Register -Scope User -VerbName RenameHubTest -Title "RenameHub Classic Test" -DllPath .\build\bin\Release\RenameHubShellExt.dll

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-classic-register.ps1 -Action Unregister -Scope User -VerbName RenameHubTest

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-classic-register.ps1 -Action Status -VerbName RenameHubTest
#>
[CmdletBinding()]
param(
  [ValidateSet('Register', 'Unregister', 'Status')]
  [string]$Action = 'Status',
  [ValidateSet('User', 'Machine')]
  [string]$Scope = 'User',
  [string]$VerbName = 'RenameHub',
  [string]$Clsid = '{6F1D2A3B-4C5E-4A7B-9D8C-1E2F3A4B5C6D}',
  [string]$DllPath = '',
  [string]$Title = 'RenameHub',
  [string]$Tooltip = 'Rename selected items with RenameHub',
  [string]$MultiSelectModel = 'Player'
)

$ErrorActionPreference = 'Stop'

function Write-Step([string]$Message) {
  Write-Host ('[shell-modern-classic] ' + $Message)
}

function Get-IsAdministrator {
  $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
  $principal = New-Object Security.Principal.WindowsPrincipal($identity)
  return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-RegistryBase {
  param([string]$ScopeName)
  if ($ScopeName -eq 'Machine') {
    return [Microsoft.Win32.Registry]::LocalMachine
  }
  return [Microsoft.Win32.Registry]::CurrentUser
}

function ConvertTo-SubKey {
  param([string]$Path, [string]$ScopeName)
  $prefix = 'HKCU:\'
  if ($ScopeName -eq 'Machine') { $prefix = 'HKLM:\' }
  if ($Path.StartsWith($prefix, [System.StringComparison]::OrdinalIgnoreCase)) {
    return $Path.Substring($prefix.Length).TrimStart('\')
  }
  return $Path.TrimStart('\')
}

function Set-RegString {
  param([string]$Path, [string]$Name, [string]$Value)
  $base = Get-RegistryBase -ScopeName $Scope
  $subKey = ConvertTo-SubKey -Path $Path -ScopeName $Scope
  $key = $base.CreateSubKey($subKey, [Microsoft.Win32.RegistryKeyPermissionCheck]::ReadWriteSubTree)
  if ($null -eq $key) { throw ('could not open registry key ' + $Path) }
  try {
    $valueName = $Name
    if ($valueName -eq '(default)') { $valueName = '' }
    $key.SetValue($valueName, $Value, [Microsoft.Win32.RegistryValueKind]::String)
  } finally {
    $key.Close()
  }
}

function Test-RegKey {
  param([string]$Path)
  $base = Get-RegistryBase -ScopeName $Scope
  $subKey = ConvertTo-SubKey -Path $Path -ScopeName $Scope
  $key = $base.OpenSubKey($subKey, $false)
  if ($null -eq $key) { return $false }
  $key.Close()
  return $true
}

function Get-RegString {
  param([string]$Path, [string]$Name)
  $base = Get-RegistryBase -ScopeName $Scope
  $subKey = ConvertTo-SubKey -Path $Path -ScopeName $Scope
  $key = $base.OpenSubKey($subKey, $false)
  if ($null -eq $key) { return '' }
  try {
    $valueName = $Name
    if ($valueName -eq '(default)') { $valueName = '' }
    $value = $key.GetValue($valueName)
    if ($null -eq $value) { return '' }
    return [string]$value
  } finally {
    $key.Close()
  }
}

function Remove-RegTree {
  param([string]$Path)
  $base = Get-RegistryBase -ScopeName $Scope
  $subKey = ConvertTo-SubKey -Path $Path -ScopeName $Scope
  try {
    $base.DeleteSubKeyTree($subKey, $false)
  } catch {
  }
}

$classesRoot = 'HKCU:\Software\Classes'
if ($Scope -eq 'Machine') {
  $classesRoot = 'HKLM:\Software\Classes'
}
$verbRoots = @(
  ($classesRoot + '\*\shell\' + $VerbName),
  ($classesRoot + '\Directory\shell\' + $VerbName),
  ($classesRoot + '\Drive\shell\' + $VerbName),
  ($classesRoot + '\Directory\Background\shell\' + $VerbName)
)
$clsidKey = $classesRoot + '\CLSID\' + $Clsid
$inprocKey = $clsidKey + '\InprocServer32'

if ($Action -eq 'Status') {
  Write-Host ('Scope: ' + $Scope + ' VerbName: ' + $VerbName + ' CLSID: ' + $Clsid)
  Write-Host ('CLSID key: ' + (Test-RegKey -Path $clsidKey))
  if (Test-RegKey -Path $inprocKey) {
    Write-Host ('  InprocServer32: ' + (Get-RegString -Path $inprocKey -Name '(default)') + ' ThreadingModel=' + (Get-RegString -Path $inprocKey -Name 'ThreadingModel'))
  }
  foreach ($verb in $verbRoots) {
    if (Test-RegKey -Path $verb) {
      Write-Host ('  ' + $verb + ' title=' + (Get-RegString -Path $verb -Name 'MUIVerb') + ' handler=' + (Get-RegString -Path $verb -Name 'ExplorerCommandHandler') + ' multi=' + (Get-RegString -Path $verb -Name 'MultiSelectModel'))
    } else {
      Write-Host ('  ' + $verb + ' MISSING')
    }
  }
  exit 0
}

if ($Scope -eq 'Machine' -and -not (Get-IsAdministrator)) {
  Write-Error '-Scope Machine requires an elevated PowerShell session.'
  exit 5
}

if ($Action -eq 'Register') {
  if (-not $DllPath -or -not (Test-Path -LiteralPath $DllPath -PathType Leaf)) {
    Write-Error 'Register requires -DllPath pointing to RenameHubShellExt.dll'
    exit 6
  }
  $resolvedDll = (Resolve-Path -LiteralPath $DllPath).Path
  Set-RegString -Path $clsidKey -Name '(default)' -Value 'RenameHub Shell Extension'
  Set-RegString -Path $inprocKey -Name '(default)' -Value $resolvedDll
  Set-RegString -Path $inprocKey -Name 'ThreadingModel' -Value 'Apartment'
  foreach ($verb in $verbRoots) {
    Set-RegString -Path $verb -Name '(default)' -Value $Title
    Set-RegString -Path $verb -Name 'MUIVerb' -Value $Title
    Set-RegString -Path $verb -Name 'ExplorerCommandHandler' -Value $Clsid
    Set-RegString -Path $verb -Name 'MultiSelectModel' -Value $MultiSelectModel
  }
  Write-Step ('registered ' + $verbRoots.Count + ' verb keys under ' + $Scope + ' for ' + $Clsid)
  Write-Step ('DLL: ' + $resolvedDll)
  Write-Host ('SHELL_CLASSIC_REGISTER_OK scope=' + $Scope + ' verb=' + $VerbName + ' clsid=' + $Clsid)
  exit 0
}

if ($Action -eq 'Unregister') {
  foreach ($verb in $verbRoots) {
    Remove-RegTree -Path $verb
  }
  Remove-RegTree -Path $clsidKey
  Write-Step ('removed classic verb keys and CLSID under ' + $Scope)
  Write-Host ('SHELL_CLASSIC_UNREGISTER_OK scope=' + $Scope + ' verb=' + $VerbName)
  exit 0
}
