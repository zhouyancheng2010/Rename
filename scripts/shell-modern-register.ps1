<#
.SYNOPSIS
  Registers, unregisters or inspects the RenameHub Windows 11 modern context menu
  sparse MSIX package.

.DESCRIPTION
  Install:
    1. Validates Windows 11 22H2+ (build 22621+) and the external location
       (must contain RenameHubShellExt.dll and RenameHub.exe).
    2. Trusts the package signing certificate in LocalMachine\TrustedPeople when
       the signature is not already trusted (requires elevation; a CurrentUser
       TrustedPeople entry alone was not sufficient on Windows 11 26200).
    3. Grants ALL APPLICATION PACKAGES read/execute on the external location so
       the packaged COM surrogate (dllhost.exe) can load the handler DLL.
    4. Registers the sparse package with Add-AppxPackage -ExternalLocation.
       -Scope Machine additionally provisions the package for new users
       (best-effort; verified for -Scope User only).

  Uninstall removes the package registration, optionally removes the test
  certificate trust and reverts the ACL grant. The classic registry context menu
  is never touched by this script; it remains the fallback on Windows 10 and
  when the package is removed.

  Status is read-only.

  This script does NOT restart Explorer unless -RestartExplorer is passed. New
  Explorer windows normally pick up a newly registered package; if the command
  does not appear, restart Explorer or sign out and back in.

  ASCII-only so Windows PowerShell 5.1 reads it consistently on any code page.

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-register.ps1 -Action Install -ExternalLocation "D:\Program Files\RenameHub"

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-register.ps1 -Action Uninstall -ExternalLocation "D:\Program Files\RenameHub" -RemoveCertOnUninstall

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-register.ps1 -Action Status
#>
[CmdletBinding()]
param(
  [ValidateSet('Install', 'Uninstall', 'Status')]
  [string]$Action = 'Status',
  [ValidateSet('User', 'Machine')]
  [string]$Scope = 'User',
  [string]$MsixPath = '',
  [string]$ExternalLocation = '',
  [string]$IdentityName = 'RenameHubContextMenu',
  [string]$CertPath = '',
  [string]$CertThumbprint = '',
  [switch]$SkipTrust,
  [switch]$SkipAcl,
  [switch]$KeepAcl,
  [switch]$RemoveCertOnUninstall,
  [switch]$RestartExplorer,
  [switch]$AllowMissingApp
)

$ErrorActionPreference = 'Stop'

function Write-Step([string]$Message) {
  Write-Host ('[shell-modern-register] ' + $Message)
}

function Get-IsAdministrator {
  $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
  $principal = New-Object Security.Principal.WindowsPrincipal($identity)
  return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-WindowsBuild {
  return [Environment]::OSVersion.Version.Build
}

function Find-LatestMsix {
  param([string]$Root)
  $candidates = @(Get-ChildItem -LiteralPath $Root -Filter 'RenameHubContextMenu-*-x64-sparse.msix' -ErrorAction SilentlyContinue |
    Sort-Object LastWriteTime -Descending)
  if ($candidates.Count -eq 0) {
    return ''
  }
  return $candidates[0].FullName
}

function Get-PackageSigner {
  param([string]$Path)
  $signature = Get-AuthenticodeSignature -LiteralPath $Path
  return $signature
}

function Test-TrustedPeopleHasThumbprint {
  param([string]$Thumbprint)
  if (-not $Thumbprint) { return $false }
  $stores = @('Cert:\LocalMachine\TrustedPeople', 'Cert:\CurrentUser\TrustedPeople')
  foreach ($store in $stores) {
    $found = Get-ChildItem -Path $store -ErrorAction SilentlyContinue |
      Where-Object { $_.Thumbprint -eq $Thumbprint }
    if ($found) { return $true }
  }
  return $false
}

function Add-TrustedPeopleCertificate {
  param([string]$CerPath, [bool]$IsAdmin)
  if ($IsAdmin) {
    $output = & certutil.exe -addstore -f TrustedPeople $CerPath 2>&1
    if ($LASTEXITCODE -ne 0) {
      throw ('certutil -addstore TrustedPeople failed: ' + ($output -join ' '))
    }
    return 'LocalMachine\TrustedPeople'
  }
  Import-Certificate -FilePath $CerPath -CertStoreLocation 'Cert:\CurrentUser\TrustedPeople' | Out-Null
  return 'CurrentUser\TrustedPeople'
}

function Remove-TrustedPeopleCertificate {
  param([string]$Thumbprint)
  if (-not $Thumbprint) { return }
  foreach ($store in @('TrustedPeople', 'Root')) {
    & certutil.exe -delstore $store $Thumbprint 2>&1 | Out-Null
    & certutil.exe -user -delstore $store $Thumbprint 2>&1 | Out-Null
  }
}

function Grant-AppContainerRead {
  param([string]$Directory, [bool]$AllowMissingApp)
  $sid = '*S-1-15-2-1'
  $targets = @(
    $Directory,
    (Join-Path $Directory 'RenameHubShellExt.dll'),
    (Join-Path $Directory 'RenameHubShellExt.ico'),
    (Join-Path $Directory 'RenameHub.exe')
  )
  $granted = @()
  foreach ($target in $targets) {
    if (-not (Test-Path -LiteralPath $target)) {
      if ($target -like '*RenameHub.exe' -and $AllowMissingApp) {
        Write-Step ('ACL: skipping missing ' + $target + ' (-AllowMissingApp)')
        continue
      }
      if ($target -like '*RenameHubShellExt.ico') {
        Write-Step ('ACL: optional icon not present, skipping ' + $target)
        continue
      }
      throw ('ACL target missing: ' + $target)
    }
    $output = & icacls.exe $target /grant ($sid + ':(RX)') 2>&1
    if ($LASTEXITCODE -ne 0) {
      throw ('icacls grant failed for ' + $target + ': ' + ($output -join ' '))
    }
    $granted += $target
  }
  return $granted
}

function Revoke-AppContainerRead {
  param([string]$Directory)
  if (-not $Directory -or -not (Test-Path -LiteralPath $Directory)) { return }
  $sid = '*S-1-15-2-1'
  foreach ($target in @(
      (Join-Path $Directory 'RenameHub.exe'),
      (Join-Path $Directory 'RenameHubShellExt.ico'),
      (Join-Path $Directory 'RenameHubShellExt.dll'),
      $Directory)) {
    if (Test-Path -LiteralPath $target) {
      & icacls.exe $target /remove $sid 2>&1 | Out-Null
    }
  }
}

function Restart-ExplorerShell {
  Write-Step 'restarting Explorer (all Explorer windows will close)'
  Get-Process -Name explorer -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
  Start-Sleep -Seconds 2
  Start-Process explorer.exe
  Start-Sleep -Seconds 2
}

function Get-StatePath {
  $repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
  $dir = Join-Path $repoRoot 'build\shell-modern\package'
  return (Join-Path $dir 'install-state.json')
}

function Save-InstallState {
  param([hashtable]$State)
  try {
    $path = Get-StatePath
    $dir = Split-Path -Parent $path
    if (-not (Test-Path -LiteralPath $dir)) {
      New-Item -ItemType Directory -Force -Path $dir | Out-Null
    }
    $State | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $path -Encoding UTF8
  } catch {
    Write-Warning ('could not write install state: ' + $_.Exception.Message)
  }
}

function Load-InstallState {
  try {
    $path = Get-StatePath
    if (Test-Path -LiteralPath $path) {
      return (Get-Content -LiteralPath $path -Raw | ConvertFrom-Json)
    }
  } catch {
  }
  return $null
}

$isAdmin = Get-IsAdministrator
$build = Get-WindowsBuild
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$defaultPackageDir = Join-Path $repoRoot 'build\shell-modern\package'

if ($Action -eq 'Status') {
  Write-Host ('OS build: ' + $build + ' (modern menu requires Windows 11 22H2 / 22621+)')
  Write-Host ('Administrator: ' + $isAdmin)
  Write-Host ('Scope: ' + $Scope)
  if ($build -lt 22621) {
    Write-Host 'Modern menu: NOT SUPPORTED on this OS build; the classic registry menu remains the supported entry.'
  }
  $packages = @(Get-AppxPackage -Name $IdentityName -ErrorAction SilentlyContinue)
  Write-Host ('Installed packages (current user): ' + $packages.Count)
  $externalFromState = ''
  $state = Load-InstallState
  if ($state -and $state.ExternalLocation) { $externalFromState = [string]$state.ExternalLocation }
  foreach ($package in $packages) {
    Write-Host ('  package: ' + $package.PackageFullName + ' status=' + $package.Status + ' location=' + $package.InstallLocation)
    try {
      $manifest = Get-AppxPackageManifest -Package $package.PackageFullName
      $extensions = [string]$manifest.Package.Applications.Application.Extensions.OuterXml
      $hasMenus = $extensions -match 'windows\.fileExplorerContextMenus'
      $hasCom = $extensions -match 'windows\.comServer'
      Write-Host ('  extensions: fileExplorerContextMenus=' + $hasMenus + ' comServer=' + $hasCom)
    } catch {
      Write-Host ('  manifest inspection failed: ' + $_.Exception.Message)
    }
    Write-Host ('  package status: ' + $package.Status + ' signatureKind=' + $package.SignatureKind)
  }
  $msix = $MsixPath
  if (-not $msix) { $msix = Find-LatestMsix -Root $defaultPackageDir }
  if ($msix -and (Test-Path -LiteralPath $msix -PathType Leaf)) {
    $sig = Get-AuthenticodeSignature -LiteralPath $msix
    Write-Host ('MSIX: ' + $msix)
    Write-Host ('  signature: ' + $sig.Status + ' subject=' + $sig.SignerCertificate.Subject + ' thumbprint=' + $sig.SignerCertificate.Thumbprint)
    Write-Host ('  cert trusted in TrustedPeople: ' + (Test-TrustedPeopleHasThumbprint -Thumbprint $sig.SignerCertificate.Thumbprint))
  } else {
    Write-Host 'MSIX: not built (run scripts/shell-modern-build.ps1)'
  }
  $external = $ExternalLocation
  if (-not $external) { $external = $externalFromState }
  if ($external) {
    Write-Host ('External location: ' + $external)
    $dll = Join-Path $external 'RenameHubShellExt.dll'
    $exe = Join-Path $external 'RenameHub.exe'
    Write-Host ('  RenameHubShellExt.dll: ' + (Test-Path -LiteralPath $dll))
    Write-Host ('  RenameHub.exe: ' + (Test-Path -LiteralPath $exe))
    if (Test-Path -LiteralPath $dll) {
      $acl = & icacls.exe $dll 2>&1 | Out-String
      Write-Host ('  ALL APPLICATION PACKAGES ACL on DLL: ' + ($acl -match 'S-1-15-2-1'))
    }
  }
  $classicKeys = @(
    'HKLM:\Software\Classes\*\shell\RenameHub',
    'HKLM:\Software\Classes\Directory\shell\RenameHub',
    'HKLM:\Software\Classes\Drive\shell\RenameHub',
    'HKLM:\Software\Classes\Directory\Background\shell\RenameHub',
    'HKCU:\Software\Classes\*\shell\RenameHub',
    'HKCU:\Software\Classes\Directory\shell\RenameHub',
    'HKCU:\Software\Classes\Drive\shell\RenameHub',
    'HKCU:\Software\Classes\Directory\Background\shell\RenameHub'
  )
  Write-Host 'Classic menu registry keys:'
  foreach ($key in $classicKeys) {
    if (Test-Path -LiteralPath $key) {
      $props = Get-ItemProperty -LiteralPath $key
      Write-Host ('  ' + $key + ' handler=' + $props.ExplorerCommandHandler + ' multi=' + $props.MultiSelectModel)
    }
  }
  Write-Host ('SHELL_MODERN_STATUS installed=' + ($packages.Count -gt 0) + ' build=' + $build)
  exit 0
}

if ($Action -eq 'Install') {
  if ($build -lt 22621) {
    Write-Error ('Modern context menu requires Windows 11 22H2 (build 22621) or later; this system is build ' + $build + '. The classic registry menu remains available on Windows 10.')
    exit 5
  }
  if (-not $MsixPath) {
    $MsixPath = Find-LatestMsix -Root $defaultPackageDir
  }
  if (-not $MsixPath -or -not (Test-Path -LiteralPath $MsixPath -PathType Leaf)) {
    Write-Error ('MSIX not found. Build it with scripts/shell-modern-build.ps1 or pass -MsixPath. Searched: ' + $defaultPackageDir)
    exit 6
  }
  $MsixPath = (Resolve-Path -LiteralPath $MsixPath).Path
  if (-not $ExternalLocation) {
    Write-Error 'Install requires -ExternalLocation (the installation directory containing RenameHubShellExt.dll and RenameHub.exe).'
    exit 6
  }
  if (-not (Test-Path -LiteralPath $ExternalLocation -PathType Container)) {
    Write-Error ('External location does not exist: ' + $ExternalLocation)
    exit 6
  }
  $ExternalLocation = (Resolve-Path -LiteralPath $ExternalLocation).Path
  $dllPath = Join-Path $ExternalLocation 'RenameHubShellExt.dll'
  $exePath = Join-Path $ExternalLocation 'RenameHub.exe'
  if (-not (Test-Path -LiteralPath $dllPath -PathType Leaf)) {
    Write-Error ('RenameHubShellExt.dll not found in external location: ' + $ExternalLocation)
    exit 6
  }
  if (-not (Test-Path -LiteralPath $exePath -PathType Leaf) -and -not $AllowMissingApp) {
    Write-Error ('RenameHub.exe not found in external location: ' + $ExternalLocation + ' (pass -AllowMissingApp only for isolated testing)')
    exit 6
  }

  $signature = Get-PackageSigner -Path $MsixPath
  if ($signature.Status -eq 'NotSigned') {
    Write-Error ('MSIX is not signed: ' + $MsixPath)
    exit 9
  }
  $signer = $signature.SignerCertificate
  $thumbprint = $signer.Thumbprint
  $cerPath = $CertPath
  $cleanupCer = $false
  if (-not $cerPath) {
    $cerPath = Join-Path $env:TEMP ('renamehub-modern-' + [guid]::NewGuid().ToString('N') + '.cer')
    Export-Certificate -Cert $signer -FilePath $cerPath -Type CERT | Out-Null
    $cleanupCer = $true
  }

  try {
    if (-not $SkipTrust) {
      if ($signature.Status -eq 'Valid') {
        Write-Step ('package signature already trusted (' + $thumbprint + ')')
      } else {
        $store = Add-TrustedPeopleCertificate -CerPath $cerPath -IsAdmin $isAdmin
        Write-Step ('trusted signing certificate ' + $thumbprint + ' in ' + $store)
        $afterTrust = Get-PackageSigner -Path $MsixPath
        if ($afterTrust.Status -ne 'Valid') {
          throw ('certificate trust did not validate the package signature: ' + $afterTrust.Status)
        }
      }
    } else {
      Write-Step 'certificate trust skipped (-SkipTrust)'
    }

    if (-not $SkipAcl) {
      $granted = Grant-AppContainerRead -Directory $ExternalLocation -AllowMissingApp ([bool]$AllowMissingApp)
      Write-Step ('granted ALL APPLICATION PACKAGES read/execute on ' + $granted.Count + ' path(s)')
    } else {
      Write-Step 'ACL grant skipped (-SkipAcl)'
    }

    $existing = @(Get-AppxPackage -Name $IdentityName -ErrorAction SilentlyContinue)
    foreach ($package in $existing) {
      Write-Step ('removing existing package ' + $package.PackageFullName)
      Remove-AppxPackage -Package $package.PackageFullName
    }
    Start-Sleep -Milliseconds 500

    Write-Step ('registering ' + $MsixPath + ' with external location ' + $ExternalLocation)
    Add-AppxPackage -Path $MsixPath -ExternalLocation $ExternalLocation -ErrorAction Stop
    if ($Scope -eq 'Machine') {
      if (-not $isAdmin) {
        throw '-Scope Machine requires an elevated PowerShell session.'
      }
      Write-Step 'provisioning package for new users (best-effort; User scope is the verified path)'
      Add-AppxProvisionedPackage -Online -PackagePath $MsixPath -ErrorAction Stop | Out-Null
    }

    $installed = @(Get-AppxPackage -Name $IdentityName -ErrorAction SilentlyContinue)
    if ($installed.Count -eq 0) {
      throw 'Add-AppxPackage returned success but the package is not registered for the current user.'
    }
    foreach ($package in $installed) {
      Write-Step ('registered: ' + $package.PackageFullName + ' status=' + $package.Status)
    }
    Save-InstallState -State @{
      IdentityName = $IdentityName
      PackageFullName = $installed[0].PackageFullName
      ExternalLocation = $ExternalLocation
      CertThumbprint = $thumbprint
      Scope = $Scope
      InstalledAt = (Get-Date).ToString('o')
    }
    if ($RestartExplorer) {
      Restart-ExplorerShell
    } else {
      Write-Step 'Explorer was not restarted. Open a new Explorer window; if the command is missing, restart Explorer or sign out and back in.'
    }
    Write-Host ('SHELL_MODERN_INSTALL_OK package=' + $installed[0].PackageFullName + ' external=' + $ExternalLocation)
    exit 0
  } catch {
    Write-Error ('modern menu install failed: ' + $_.Exception.Message)
    exit 7
  } finally {
    if ($cleanupCer -and (Test-Path -LiteralPath $cerPath)) {
      Remove-Item -LiteralPath $cerPath -Force -ErrorAction SilentlyContinue
    }
  }
}

if ($Action -eq 'Uninstall') {
  $state = Load-InstallState
  if (-not $ExternalLocation -and $state -and $state.ExternalLocation) {
    $ExternalLocation = [string]$state.ExternalLocation
  }
  $removed = 0
  try {
    if ($Scope -eq 'Machine' -and $isAdmin) {
      $provisioned = @(Get-AppxProvisionedPackage -Online -ErrorAction SilentlyContinue |
        Where-Object { $_.DisplayName -eq $IdentityName })
      foreach ($entry in $provisioned) {
        Remove-AppxProvisionedPackage -Online -PackageName $entry.PackageName -ErrorAction SilentlyContinue | Out-Null
        Write-Step ('removed provisioned package ' + $entry.PackageName)
      }
      $allUsers = @(Get-AppxPackage -AllUsers -Name $IdentityName -ErrorAction SilentlyContinue)
      foreach ($package in $allUsers) {
        Remove-AppxPackage -Package $package.PackageFullName -AllUsers -ErrorAction SilentlyContinue
        $removed++
      }
    }
    $current = @(Get-AppxPackage -Name $IdentityName -ErrorAction SilentlyContinue)
    foreach ($package in $current) {
      Remove-AppxPackage -Package $package.PackageFullName
      $removed++
      Write-Step ('removed package ' + $package.PackageFullName)
    }
    if ($removed -eq 0) {
      Write-Step 'no registered package was found for the current user'
    }
    if (-not $KeepAcl -and $ExternalLocation) {
      Revoke-AppContainerRead -Directory $ExternalLocation
      Write-Step ('reverted ALL APPLICATION PACKAGES ACL on ' + $ExternalLocation)
    }
    if ($RemoveCertOnUninstall) {
      $thumbprint = $CertThumbprint
      if (-not $thumbprint) {
        $msix = $MsixPath
        if (-not $msix) { $msix = Find-LatestMsix -Root $defaultPackageDir }
        if ($msix -and (Test-Path -LiteralPath $msix)) {
          $thumbprint = (Get-AuthenticodeSignature -LiteralPath $msix).SignerCertificate.Thumbprint
        }
      }
      if (-not $thumbprint -and $state -and $state.CertThumbprint) {
        $thumbprint = [string]$state.CertThumbprint
      }
      if ($thumbprint) {
        Remove-TrustedPeopleCertificate -Thumbprint $thumbprint
        Write-Step ('removed certificate trust for ' + $thumbprint + ' (best-effort)')
      }
    }
    $statePath = Get-StatePath
    if (Test-Path -LiteralPath $statePath) {
      Remove-Item -LiteralPath $statePath -Force -ErrorAction SilentlyContinue
    }
    if ($RestartExplorer) {
      Restart-ExplorerShell
    } else {
      Write-Step 'Explorer was not restarted. Close existing Explorer windows or restart Explorer to fully unload the package registration.'
    }
    $remaining = @(Get-AppxPackage -Name $IdentityName -ErrorAction SilentlyContinue)
    if ($remaining.Count -gt 0) {
      throw ('package still registered after uninstall: ' + $remaining[0].PackageFullName)
    }
    Write-Host ('SHELL_MODERN_UNINSTALL_OK removed=' + $removed)
    exit 0
  } catch {
    Write-Error ('modern menu uninstall failed: ' + $_.Exception.Message)
    exit 8
  }
}
