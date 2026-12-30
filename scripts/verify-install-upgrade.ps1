<#
.SYNOPSIS
  DEP-009 upgrade / downgrade verification for RenameHub Windows packages.

.DESCRIPTION
  The script is safe by default: without -Execute it only prints the current
  state and the planned steps (same as -DryRun). With -Execute it performs:

    1. Baseline snapshot (installed version, service/SCM, context menu, AppPath,
       Hub version, uninstall entries, processes).
    2. Unless -SkipUninstall is set: uninstall the existing installation
       (MSI product code or NSIS Uninstall.exe, auto-detected) and verify the
       removal.
    3. Install -PackagePath silently (clean install).
    4. Re-install / upgrade the SAME package over the existing installation
       (MSI: REINSTALL=ALL REINSTALLMODE=vomus; NSIS: setup.exe /S).
    5. Verify service, SCM recovery actions, context menu, AppPath, versions,
       Hub health, isolated Hub binary and residue (duplicate uninstall
       entries, stale HKCU menu keys, old install directories, stale
       processes, user data preservation).
    6. Downgrade check when an older package is available: pass
       -PreviousPackagePath, or let the script pick the newest older package
       of the same kind under artifacts/win. MSI MajorUpgrade is expected to
       block a downgrade (error 1603/1638) and keep the current version intact;
       NSIS has no version guard and overwrites the installation, after which
       the current package is re-installed unless -SkipRestore is set. When no
       older package exists the downgrade step is recorded as SKIP with the
       reason.
    7. All evidence is written to
       artifacts/release/install-verification/<timestamp>/ (result.json,
       summary.md and raw snapshots/logs).

  -SkipUninstall skips step 2 so the test covers an in-place upgrade from the
  currently installed version. Destructive steps require an elevated
  PowerShell window; the script never stops or starts the Go control plane on
  18081 and never deletes user data. The RenameHubAgent service and the Local
  Hub on port 18420 are briefly interrupted by design.

  Examples:
    # Plan only (safe)
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-upgrade.ps1 -PackagePath .\artifacts\win\RenameHub-0.1.0.msi

    # Execute reinstall/upgrade + downgrade check (elevated; destructive)
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-upgrade.ps1 -PackagePath .\artifacts\win\RenameHub-0.1.0.msi -Execute

    # In-place upgrade over the current installation, with an explicit older package
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-upgrade.ps1 -PackagePath .\artifacts\win\RenameHub-0.1.0-setup.exe -SkipUninstall -PreviousPackagePath .\artifacts\win\RenameHub-0.0.9-setup.exe -Execute

.NOTES
  ASCII-only so Windows PowerShell 5.1 reads it consistently on any code page.
  Current packages are unsigned test builds; the result is local development
  evidence and is not an AcceptanceHub verification or signature.
#>
[CmdletBinding()]
param(
  [string]$PackagePath = '',
  [ValidateSet('Auto', 'Nsis', 'Msi')]
  [string]$PackageKind = 'Auto',
  [string]$PreviousPackagePath = '',
  [ValidateSet('Auto', 'Nsis', 'Msi')]
  [string]$PreviousPackageKind = 'Auto',
  [string]$InstallDir = '',
  [string]$EvidenceDir = '',
  [int]$HubPort = 18420,
  [int]$TimeoutSeconds = 240,
  [switch]$Execute,
  [switch]$DryRun,
  [switch]$SkipUninstall,
  [switch]$SkipRestore,
  [switch]$SkipIsolatedHub,
  [switch]$SkipEventLog
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'install-verify-common.ps1')

function Stop-WithPreconditionError {
  param([string]$Message)
  Write-RhError $Message
  exit 2
}

function Write-StateSummary {
  param([object]$State, [int]$Port)
  Write-RhInfo ('  Installed      : ' + $State.Installed + ' (kind=' + $State.Kind + ')')
  Write-RhInfo ('  InstallDir     : ' + $State.InstallDir)
  Write-RhInfo ('  Version        : ' + $State.Version + ' (package.json=' + $State.PackageJsonVersion + ', exe=' + $State.ExeFileVersion + ', registry=' + $State.RegistryVersion + ')')
  Write-RhInfo ('  Service        : exists=' + $State.Service.Exists + ' status=' + $State.Service.Status + ' start=' + [string]$State.Service.RegistryStart + ' delayed=' + [string]$State.Service.RegistryDelayedAutostart)
  Write-RhInfo ('  Context menu   : HKLM CLSID=' + [bool]($State.ContextMenu.ClsidHklm) + ' HKCU CLSID=' + $State.ContextMenu.HkcuClsidPresent + ' DLL=' + $State.ContextMenu.InprocServer32)
  Write-RhInfo ('  AppPath        : HKLM=' + $State.AppPathHklm + ' HKCU=' + $State.AppPathHkcu)
  Write-RhInfo ('  Uninstall keys : count=' + @($State.UninstallEntries).Count + ' product=' + $State.MsiProductCode)
  Write-RhInfo ('  Hub health     : ok=' + $State.HubHealth.Ok + ' version=' + $State.HubHealth.Version + ' port=' + $Port)
}

function Get-UserDataPreservationChecks {
  param(
    [System.Collections.ArrayList]$Checks,
    [object]$Before,
    [object]$After,
    [string]$Prefix
  )
  $checked = 0
  $preserved = $true
  $detail = @()
  foreach ($before in @($Before.UserData)) {
    if (-not $before.Exists) {
      continue
    }
    $checked++
    $afterItem = @($After.UserData | Where-Object { $_.Label -eq $before.Label })[0]
    $existsNow = ($afterItem -and $afterItem.Exists)
    if (-not $existsNow) {
      $preserved = $false
    }
    $detail += ($before.Label + '=' + [bool]$existsNow)
  }
  if ($checked -eq 0) {
    Add-RhCheck -Checks $Checks -Id ($Prefix + '-USERDATA-PRESERVED') -Area 'Data' -Description 'Existing user data directories survive the upgrade' -Status 'SKIP' -Detail 'no user data directory existed in the baseline'
  } else {
    Add-RhCheck -Checks $Checks -Id ($Prefix + '-USERDATA-PRESERVED') -Area 'Data' -Description 'Existing user data directories survive the upgrade' -Status $(if ($preserved) { 'PASS' } else { 'FAIL' }) -Detail ($detail -join '; ')
  }
}

$repoRoot = Get-RhRepoRoot
$environment = Get-RhEnvironmentInfo -HubPort $HubPort
$checks = New-RhCheckList
$notes = New-Object System.Collections.Generic.List[string]
$data = [ordered]@{}
$metadata = [ordered]@{
  Mode = 'UpgradeDowngrade'
  Package = $PackagePath
  PackageKind = $PackageKind
  PreviousPackage = $PreviousPackagePath
  RequestedInstallDir = $InstallDir
  HubPort = $HubPort
}
$exitCode = 0
$hasFailure = $false
$evidence = ''
$package = $null
$previousPackage = $null
$previousSource = 'none'

if ($Execute -and $DryRun) {
  Stop-WithPreconditionError '-Execute and -DryRun cannot be combined.'
}
if (-not $Execute) {
  $DryRun = $true
}

Write-RhSection ('RenameHub upgrade/downgrade verification: execute=' + $Execute + ', dryRun=' + $DryRun)
Write-RhInfo ('  Machine: ' + $environment.ComputerName + ' / ' + $environment.OsCaption + ' ' + $environment.OsVersion + ' (build ' + $environment.OsBuild + ')')
Write-RhInfo ('  PowerShell: ' + $environment.PowerShellVersion + ' admin=' + $environment.IsAdministrator)
Write-RhInfo ('  Repo: ' + $environment.RepoRoot + ' VERSION=' + $environment.RepoVersion + ' git=' + $environment.GitCommit + ' dirty=' + $environment.GitDirtyFiles)

# ---------------------------------------------------------------------------
# Package resolution and preconditions
# ---------------------------------------------------------------------------
if ($PackagePath) {
  try {
    $package = Get-RhPackageInfo -Path $PackagePath -Kind $PackageKind
  } catch {
    Stop-WithPreconditionError $_.Exception.Message
  }
  if (-not $package.Version) {
    Stop-WithPreconditionError ('Could not determine package version from filename: ' + $package.FileName)
  }
  if ($null -ne $package.ChecksumMatch -and $package.ChecksumMatch -eq $false) {
    Stop-WithPreconditionError ('SHA256 mismatch for ' + $package.FileName + ': expected ' + $package.ExpectedSha256 + ', actual ' + $package.Sha256)
  }
  $metadata['Package'] = $package.Path
  $metadata['PackageVersion'] = $package.Version
  $metadata['PackageSha256'] = $package.Sha256
  $metadata['ChecksumMatch'] = $(if ($null -eq $package.ChecksumMatch) { 'no SHA256SUMS.txt entry' } else { [string]$package.ChecksumMatch })
} elseif ($Execute) {
  Stop-WithPreconditionError '-PackagePath is required with -Execute.'
}

if ($package) {
  if ($PreviousPackagePath) {
    try {
      $previousPackage = Get-RhPackageInfo -Path $PreviousPackagePath -Kind $PreviousPackageKind
    } catch {
      Stop-WithPreconditionError $_.Exception.Message
    }
    $previousSource = 'explicit'
  } else {
    $previousPackage = Find-RhPreviousPackage -CurrentVersion $package.Version -PreferredKind $package.Kind
    if ($previousPackage) {
      $previousSource = 'auto-detected under artifacts/win'
    }
  }
  if ($previousPackage) {
    if (-not $previousPackage.Version) {
      Stop-WithPreconditionError ('Could not determine the previous package version from filename: ' + $previousPackage.FileName)
    }
    $currentVersion = [version]$package.Version
    $previousVersion = [version]$previousPackage.Version
    if ($previousVersion -ge $currentVersion) {
      Stop-WithPreconditionError ('Previous package version (' + $previousPackage.Version + ') must be lower than the current package version (' + $package.Version + ').')
    }
    if ($previousPackage.Kind -ne $package.Kind) {
      Stop-WithPreconditionError ('Previous package kind (' + $previousPackage.Kind + ') must match the current package kind (' + $package.Kind + '); cross-kind downgrade is not a supported upgrade path.')
    }
    if ($null -ne $previousPackage.ChecksumMatch -and $previousPackage.ChecksumMatch -eq $false) {
      Stop-WithPreconditionError ('SHA256 mismatch for previous package ' + $previousPackage.FileName + '.')
    }
    $metadata['PreviousPackage'] = $previousPackage.Path
    $metadata['PreviousPackageVersion'] = $previousPackage.Version
    $metadata['PreviousPackageSource'] = $previousSource
    $metadata['PreviousPackageSha256'] = $previousPackage.Sha256
  } else {
    $metadata['PreviousPackageSource'] = 'none (no older same-kind package under artifacts/win and -PreviousPackagePath was not provided)'
  }
}

if ($Execute) {
  if (-not $environment.IsAdministrator) {
    Stop-WithPreconditionError '-Execute requires an elevated PowerShell window (Run as administrator).'
  }
  $evidence = Resolve-RhEvidenceDirectory -RootName 'install-verification' -Requested $EvidenceDir
  $metadata['EvidenceDir'] = $evidence
  Write-RhInfo ('  Evidence: ' + $evidence)
}

# ---------------------------------------------------------------------------
# Dry run
# ---------------------------------------------------------------------------
if ($DryRun) {
  Write-RhSection 'DRY RUN - no files, services, registry keys or packages will be changed'
  $state = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub -SkipEventLog
  Write-RhSection 'Current state'
  Write-StateSummary -State $state -Port $HubPort
  Write-RhSection 'Planned steps'
  $planned = New-Object System.Collections.Generic.List[string]
  if (-not $package) {
    $planned.Add('Package not provided: pass -PackagePath .\artifacts\win\RenameHub-<version>-setup.exe or .\artifacts\win\RenameHub-<version>.msi.')
  } else {
    $planned.Add('Target package: ' + $package.FileName + ' (kind=' + $package.Kind + ', version=' + $package.Version + ', sha256=' + $package.Sha256 + ').')
  }
  if ($state.Installed -and -not $SkipUninstall) {
    $planned.Add('Uninstall existing installation (' + $state.Kind + ', version ' + $state.Version + ', dir ' + $state.InstallDir + '), wait for cleanup and verify removal.')
  } elseif ($state.Installed) {
    $planned.Add('Skip pre-uninstall (-SkipUninstall): keep the existing installation and install the package over it (in-place upgrade).')
  } else {
    $planned.Add('No existing installation: install the package as a clean install.')
  }
  $planned.Add('Install the target package silently and verify service/SCM, context menu, AppPath, versions and Hub health (after-install snapshot).')
  $planned.Add('Re-install/upgrade the same package over the existing installation and verify again (after-upgrade snapshot + residue checks).')
  if ($previousPackage) {
    if ($package -and $package.Kind -eq 'Msi') {
      $planned.Add('Downgrade check: install ' + $previousPackage.FileName + ' (' + $previousPackage.Version + ') over the current version; MSI MajorUpgrade is expected to block it and keep ' + $(if ($package) { $package.Version } else { 'the current version' }) + ' intact.')
    } else {
      $planned.Add('Downgrade check: install ' + $previousPackage.FileName + ' (' + $previousPackage.Version + ') over the current version; NSIS overwrites the files and is expected to allow the downgrade.')
      if (-not $SkipRestore) {
        $planned.Add('Restore the current package after the downgrade and verify the final state.')
      } else {
        $planned.Add('Skip restore (-SkipRestore): leave the older version installed after the downgrade check.')
      }
    }
  } else {
    $planned.Add('Downgrade check: SKIPPED. No older same-kind package was found under artifacts/win; pass -PreviousPackagePath to exercise downgrade.')
  }
  $planned.Add('Write result.json, summary.md and raw snapshots/logs into artifacts/release/install-verification/<timestamp>/ (or -EvidenceDir).')
  foreach ($step in $planned) {
    Write-RhInfo ('  - ' + $step)
  }
  Write-RhInfo ''
  Write-RhInfo 'Dry run complete. Re-run with -Execute to perform the destructive upgrade/downgrade verification.'
  exit 0
}

# ---------------------------------------------------------------------------
# Execute
# ---------------------------------------------------------------------------
try {
  $baseline = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub:$SkipIsolatedHub -SkipEventLog:$SkipEventLog
  $null = Save-RhStateEvidence -Directory $evidence -Label 'baseline' -State $baseline
  Write-RhSection 'Baseline'
  Write-StateSummary -State $baseline -Port $HubPort

  # Step 1: optional initial uninstall
  $beforeInstall = $baseline
  if ($baseline.Installed -and -not $SkipUninstall) {
    Write-RhSection 'Initial uninstall of the existing installation'
    $initialUninstall = Uninstall-RhCurrentInstallation -State $baseline -LogPath (Join-Path $evidence 'initial-uninstall-msi.log') -TimeoutSeconds $TimeoutSeconds
    Write-RhInfo ('  kind=' + $initialUninstall.Kind + ' exit=' + $initialUninstall.ExitCode + ' success=' + $initialUninstall.Success + ' duration=' + $initialUninstall.DurationSeconds + 's')
    $data['InitialUninstall'] = $initialUninstall
    Add-RhCheck -Checks $checks -Id 'INITIAL-UNINSTALL-EXIT' -Area 'Uninstall' -Description 'Existing installation uninstalled successfully' -Status $(if ($initialUninstall.Success) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $initialUninstall.ExitCode + ' kind=' + $initialUninstall.Kind + ' ' + $initialUninstall.Note)
    $clean = Wait-RhUninstallClean -InstallDir $baseline.InstallDir -TimeoutSeconds $TimeoutSeconds
    Add-RhCheck -Checks $checks -Id 'INITIAL-UNINSTALL-CLEAN' -Area 'Uninstall' -Description 'Service and RenameHub.exe disappear within the timeout' -Status $(if ($clean) { 'PASS' } else { 'FAIL' }) -Detail ('timeout=' + $TimeoutSeconds + 's installDir=' + $baseline.InstallDir)
    $afterInitialUninstall = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub:$SkipIsolatedHub -SkipEventLog:$SkipEventLog
    $null = Save-RhStateEvidence -Directory $evidence -Label 'after-initial-uninstall' -State $afterInitialUninstall
    Add-RhUninstalledChecks -Checks $checks -State $afterInitialUninstall -Baseline $baseline -Prefix 'INITIAL-UNINSTALL'
    $beforeInstall = $afterInitialUninstall
  } elseif ($baseline.Installed) {
    Add-RhCheck -Checks $checks -Id 'INITIAL-UNINSTALL' -Area 'Uninstall' -Description 'Existing installation was uninstalled before the clean install' -Status 'SKIP' -Detail '-SkipUninstall: in-place upgrade over existing installation'
    $notes.Add('-SkipUninstall was set: step 1 (uninstall) was skipped and the package was installed over the existing installation.')
  } else {
    Add-RhCheck -Checks $checks -Id 'INITIAL-UNINSTALL' -Area 'Uninstall' -Description 'Existing installation was uninstalled before the clean install' -Status 'SKIP' -Detail 'no existing installation was present'
  }

  # Step 2: clean install of the target package
  Write-RhSection ('Installing target package ' + $package.FileName)
  $installResult = Install-RhPackage -Package $package -InstallDir $InstallDir -LogPath (Join-Path $evidence 'install-msi.log')
  Write-RhInfo ('  kind=' + $installResult.Kind + ' exit=' + $installResult.ExitCode + ' success=' + $installResult.Success + ' duration=' + $installResult.DurationSeconds + 's')
  $data['Install'] = $installResult
  Add-RhCheck -Checks $checks -Id 'INSTALL-EXIT' -Area 'Install' -Description 'Target package installed successfully' -Status $(if ($installResult.Success) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $installResult.ExitCode + ' kind=' + $installResult.Kind + ' duration=' + $installResult.DurationSeconds + 's ' + $installResult.Note)
  $quickState = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub -SkipEventLog
  $installDirActual = $quickState.InstallDir
  if ($InstallDir -and ($installDirActual.TrimEnd('\') -ne $InstallDir.TrimEnd('\'))) {
    Add-RhCheck -Checks $checks -Id 'INSTALL-INSTALLDIR' -Area 'Install' -Description 'Installed directory matches -InstallDir' -Status 'FAIL' -Detail ('requested=' + $InstallDir + ' actual=' + $installDirActual)
  } elseif ($InstallDir) {
    Add-RhCheck -Checks $checks -Id 'INSTALL-INSTALLDIR' -Area 'Install' -Description 'Installed directory matches -InstallDir' -Status 'PASS' -Detail ('dir=' + $installDirActual)
  }
  $ready = Wait-RhInstallReady -InstallDir $installDirActual -HubPort $HubPort -TimeoutSeconds $TimeoutSeconds
  Add-RhCheck -Checks $checks -Id 'INSTALL-READY' -Area 'Hub' -Description 'Service is running and the Local Hub becomes healthy within the timeout' -Status $(if ($ready) { 'PASS' } else { 'FAIL' }) -Detail ('timeout=' + $TimeoutSeconds + 's installDir=' + $installDirActual)
  $afterInstall = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub:$SkipIsolatedHub -SkipEventLog:$SkipEventLog
  $null = Save-RhStateEvidence -Directory $evidence -Label 'after-install' -State $afterInstall
  Write-RhSection 'After install'
  Write-StateSummary -State $afterInstall -Port $HubPort
  Add-RhInstalledChecks -Checks $checks -State $afterInstall -Prefix 'INSTALL' -ExpectedVersion $package.Version -ExpectedKind $package.Kind
  Add-RhUpgradeResidueChecks -Checks $checks -Before $baseline -After $afterInstall -Prefix 'INSTALL' -ExpectedVersion $package.Version -ExpectedKind $package.Kind
  Get-UserDataPreservationChecks -Checks $checks -Before $baseline -After $afterInstall -Prefix 'INSTALL'

  # Step 3: reinstall / upgrade the same version
  Write-RhSection ('Re-installing / upgrading the same package ' + $package.FileName)
  $reinstallResult = Install-RhPackage -Package $package -InstallDir $InstallDir -LogPath (Join-Path $evidence 'reinstall-msi.log') -Reinstall
  Write-RhInfo ('  kind=' + $reinstallResult.Kind + ' exit=' + $reinstallResult.ExitCode + ' success=' + $reinstallResult.Success + ' duration=' + $reinstallResult.DurationSeconds + 's')
  $data['Reinstall'] = $reinstallResult
  Add-RhCheck -Checks $checks -Id 'UPGRADE-EXIT' -Area 'Upgrade' -Description 'Same-version reinstall/upgrade exited successfully' -Status $(if ($reinstallResult.Success) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $reinstallResult.ExitCode + ' kind=' + $reinstallResult.Kind + ' duration=' + $reinstallResult.DurationSeconds + 's ' + $reinstallResult.Note + $(if ($package.Kind -eq 'Msi') { ' (MSI maintenance: REINSTALL=ALL REINSTALLMODE=vomus)' } else { ' (NSIS overwrite install)' }))
  $quickUpgradeState = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub -SkipEventLog
  $readyUpgrade = Wait-RhInstallReady -InstallDir $quickUpgradeState.InstallDir -HubPort $HubPort -TimeoutSeconds $TimeoutSeconds
  Add-RhCheck -Checks $checks -Id 'UPGRADE-READY' -Area 'Hub' -Description 'Service is running and the Local Hub becomes healthy after the upgrade' -Status $(if ($readyUpgrade) { 'PASS' } else { 'FAIL' }) -Detail ('timeout=' + $TimeoutSeconds + 's installDir=' + $quickUpgradeState.InstallDir)
  $afterUpgrade = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub:$SkipIsolatedHub -SkipEventLog:$SkipEventLog
  $null = Save-RhStateEvidence -Directory $evidence -Label 'after-upgrade' -State $afterUpgrade
  Write-RhSection 'After same-version upgrade'
  Write-StateSummary -State $afterUpgrade -Port $HubPort
  Add-RhInstalledChecks -Checks $checks -State $afterUpgrade -Prefix 'UPGRADE' -ExpectedVersion $package.Version -ExpectedKind $package.Kind
  Add-RhUpgradeResidueChecks -Checks $checks -Before $afterInstall -After $afterUpgrade -Prefix 'UPGRADE' -ExpectedVersion $package.Version -ExpectedKind $package.Kind
  Get-UserDataPreservationChecks -Checks $checks -Before $baseline -After $afterUpgrade -Prefix 'UPGRADE'
  Add-RhCheck -Checks $checks -Id 'UPGRADE-SAME-VERSION' -Area 'Version' -Description 'Same-version upgrade keeps the target version installed' -Status $(if ($afterUpgrade.Version -eq $package.Version) { 'PASS' } else { 'FAIL' }) -Detail ('expected=' + $package.Version + ' actual=' + $afterUpgrade.Version)
  $data['AfterInstallVersion'] = $afterInstall.Version
  $data['AfterUpgradeVersion'] = $afterUpgrade.Version

  # Step 4: downgrade check
  $finalState = $afterUpgrade
  if ($previousPackage) {
    Write-RhSection ('Downgrade check: installing older package ' + $previousPackage.FileName + ' (version ' + $previousPackage.Version + ')')
    $downgradeResult = Install-RhPackage -Package $previousPackage -InstallDir $InstallDir -LogPath (Join-Path $evidence 'downgrade-msi.log')
    Write-RhInfo ('  kind=' + $downgradeResult.Kind + ' exit=' + $downgradeResult.ExitCode + ' success=' + $downgradeResult.Success + ' duration=' + $downgradeResult.DurationSeconds + 's')
    if ($downgradeResult.Note) {
      Write-RhInfo ('  note=' + $downgradeResult.Note)
    }
    $data['Downgrade'] = $downgradeResult
    $afterDowngrade = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub:$SkipIsolatedHub -SkipEventLog:$SkipEventLog
    $null = Save-RhStateEvidence -Directory $evidence -Label 'after-downgrade' -State $afterDowngrade
    Write-RhSection 'After downgrade attempt'
    Write-StateSummary -State $afterDowngrade -Port $HubPort

    $downgradeChangedInstall = $downgradeResult.Success -and ($afterDowngrade.Version -eq $previousPackage.Version)
    if ($package.Kind -eq 'Msi') {
      if (-not $downgradeResult.Success) {
        Add-RhCheck -Checks $checks -Id 'DOWNGRADE-EXIT' -Area 'Downgrade' -Description 'MSI MajorUpgrade blocks the downgrade to the older package' -Status 'PASS' -Detail ('exit=' + $downgradeResult.ExitCode + ' ' + $downgradeResult.Note)
      } elseif ($downgradeChangedInstall) {
        Add-RhCheck -Checks $checks -Id 'DOWNGRADE-EXIT' -Area 'Downgrade' -Description 'MSI MajorUpgrade blocks the downgrade to the older package' -Status 'WARN' -Detail ('downgrade was allowed unexpectedly (exit=' + $downgradeResult.ExitCode + '); current version will be restored')
      } else {
        Add-RhCheck -Checks $checks -Id 'DOWNGRADE-EXIT' -Area 'Downgrade' -Description 'MSI MajorUpgrade blocks the downgrade to the older package' -Status 'FAIL' -Detail ('unexpected result: exit=' + $downgradeResult.ExitCode + ' installedVersion=' + $afterDowngrade.Version)
      }
      if ($downgradeChangedInstall) {
        Add-RhCheck -Checks $checks -Id 'DOWNGRADE-CURRENT-INTACT' -Area 'Downgrade' -Description 'Current version remains installed after the blocked downgrade' -Status 'FAIL' -Detail ('installedVersion=' + $afterDowngrade.Version + ' expected=' + $package.Version)
      } else {
        Add-RhCheck -Checks $checks -Id 'DOWNGRADE-CURRENT-INTACT' -Area 'Downgrade' -Description 'Current version remains installed after the blocked downgrade' -Status 'PASS' -Detail ('installedVersion=' + $afterDowngrade.Version)
        Add-RhInstalledChecks -Checks $checks -State $afterDowngrade -Prefix 'AFTER-DOWNGRADE' -ExpectedVersion $package.Version -ExpectedKind $package.Kind
      }
      if (-not $downgradeChangedInstall) {
        Add-RhCheck -Checks $checks -Id 'RESTORE' -Area 'Downgrade' -Description 'Current package is re-installed after a downgrade attempt' -Status 'SKIP' -Detail 'downgrade was blocked; the current version stayed installed'
        $finalState = $afterDowngrade
      } elseif ($SkipRestore) {
        Add-RhCheck -Checks $checks -Id 'RESTORE' -Area 'Downgrade' -Description 'Current package is re-installed after a downgrade attempt' -Status 'SKIP' -Detail '-SkipRestore was set; the older version remains installed'
        $finalState = $afterDowngrade
        $notes.Add('The MSI downgrade was unexpectedly allowed and -SkipRestore was set; the final state is the older version.')
      } else {
        Write-RhSection ('Restoring current package ' + $package.FileName)
        $restoreResult = Install-RhPackage -Package $package -InstallDir $InstallDir -LogPath (Join-Path $evidence 'restore-msi.log')
        $data['Restore'] = $restoreResult
        $quickRestore = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub -SkipEventLog
        $readyRestore = Wait-RhInstallReady -InstallDir $quickRestore.InstallDir -HubPort $HubPort -TimeoutSeconds $TimeoutSeconds
        $afterRestore = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub:$SkipIsolatedHub -SkipEventLog:$SkipEventLog
        $null = Save-RhStateEvidence -Directory $evidence -Label 'after-restore' -State $afterRestore
        Add-RhCheck -Checks $checks -Id 'RESTORE' -Area 'Downgrade' -Description 'Current package is re-installed after a downgrade attempt' -Status $(if ($restoreResult.Success -and $afterRestore.Version -eq $package.Version -and $readyRestore) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $restoreResult.ExitCode + ' version=' + $afterRestore.Version + ' ready=' + $readyRestore)
        Add-RhInstalledChecks -Checks $checks -State $afterRestore -Prefix 'RESTORE' -ExpectedVersion $package.Version -ExpectedKind $package.Kind
        $finalState = $afterRestore
      }
    } else {
      # NSIS has no version guard: it overwrites the installation.
      if ($downgradeChangedInstall) {
        Add-RhCheck -Checks $checks -Id 'DOWNGRADE-EXIT' -Area 'Downgrade' -Description 'NSIS installer allows overwrite with the older package' -Status 'PASS' -Detail ('exit=' + $downgradeResult.ExitCode + ' installedVersion=' + $afterDowngrade.Version)
      } elseif ($downgradeResult.Success) {
        Add-RhCheck -Checks $checks -Id 'DOWNGRADE-EXIT' -Area 'Downgrade' -Description 'NSIS installer allows overwrite with the older package' -Status 'FAIL' -Detail ('installer exited 0 but installedVersion=' + $afterDowngrade.Version + ' expected=' + $previousPackage.Version)
      } else {
        Add-RhCheck -Checks $checks -Id 'DOWNGRADE-EXIT' -Area 'Downgrade' -Description 'NSIS installer allows overwrite with the older package' -Status 'FAIL' -Detail ('exit=' + $downgradeResult.ExitCode + ' ' + $downgradeResult.Note)
      }
      if ($downgradeChangedInstall) {
        $downgradeVersionOk = ($afterDowngrade.Version -eq $previousPackage.Version)
        Add-RhCheck -Checks $checks -Id 'DOWNGRADE-VERSION' -Area 'Downgrade' -Description 'Older version is installed after the NSIS downgrade' -Status $(if ($downgradeVersionOk) { 'PASS' } else { 'FAIL' }) -Detail ('expected=' + $previousPackage.Version + ' actual=' + $afterDowngrade.Version)
        Add-RhCheck -Checks $checks -Id 'DOWNGRADE-SERVICE' -Area 'Downgrade' -Description 'RenameHubAgent is running after the downgrade' -Status $(if ($afterDowngrade.Service.Status -eq 'Running') { 'PASS' } else { 'FAIL' }) -Detail ('status=' + $afterDowngrade.Service.Status)
        Add-RhCheck -Checks $checks -Id 'DOWNGRADE-HUB-HEALTH' -Area 'Downgrade' -Description 'Local Hub is healthy after the downgrade' -Status $(if ($afterDowngrade.HubHealth.Ok) { 'PASS' } else { 'FAIL' }) -Detail ('ok=' + $afterDowngrade.HubHealth.Ok + ' version=' + $afterDowngrade.HubHealth.Version + ' error=' + $afterDowngrade.HubHealth.Error)
        Add-RhCheck -Checks $checks -Id 'DOWNGRADE-VERSION-HUB' -Area 'Downgrade' -Description 'Running Hub version matches the downgraded package' -Status $(if ($afterDowngrade.HubHealth.Version -eq $previousPackage.Version) { 'PASS' } else { 'FAIL' }) -Detail ('expected=' + $previousPackage.Version + ' actual=' + $afterDowngrade.HubHealth.Version)
        $menuOk = ($afterDowngrade.ContextMenu.ClsidHklm -eq 'RenameHub Shell Extension') -and ($afterDowngrade.ContextMenu.InprocServer32 -eq (Join-Path $afterDowngrade.InstallDir 'RenameHubShellExt.dll')) -and $afterDowngrade.ContextMenu.DllExists
        Add-RhCheck -Checks $checks -Id 'DOWNGRADE-CONTEXT-MENU' -Area 'Downgrade' -Description 'Context menu registration points to the downgraded installation' -Status $(if ($menuOk) { 'PASS' } else { 'FAIL' }) -Detail ('DLL=' + $afterDowngrade.ContextMenu.InprocServer32)
        Add-RhCheck -Checks $checks -Id 'DOWNGRADE-APPPATH' -Area 'Downgrade' -Description 'AppPath points to the downgraded installation' -Status $(if (($afterDowngrade.AppPathHklm -eq (Join-Path $afterDowngrade.InstallDir 'RenameHub.exe')) -and ($afterDowngrade.AppPathHkcu -eq (Join-Path $afterDowngrade.InstallDir 'RenameHub.exe'))) { 'PASS' } else { 'FAIL' }) -Detail ('HKLM=' + $afterDowngrade.AppPathHklm + ' HKCU=' + $afterDowngrade.AppPathHkcu)
      }
      if (-not $SkipRestore) {
        Write-RhSection ('Restoring current package ' + $package.FileName)
        $restoreResult = Install-RhPackage -Package $package -InstallDir $InstallDir -LogPath (Join-Path $evidence 'restore-msi.log')
        $data['Restore'] = $restoreResult
        $quickRestore = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub -SkipEventLog
        $readyRestore = Wait-RhInstallReady -InstallDir $quickRestore.InstallDir -HubPort $HubPort -TimeoutSeconds $TimeoutSeconds
        $afterRestore = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub:$SkipIsolatedHub -SkipEventLog:$SkipEventLog
        $null = Save-RhStateEvidence -Directory $evidence -Label 'after-restore' -State $afterRestore
        Write-RhSection 'After restore'
        Write-StateSummary -State $afterRestore -Port $HubPort
        Add-RhCheck -Checks $checks -Id 'RESTORE' -Area 'Downgrade' -Description 'Current package is re-installed after the downgrade check' -Status $(if ($restoreResult.Success -and $afterRestore.Version -eq $package.Version -and $readyRestore) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $restoreResult.ExitCode + ' version=' + $afterRestore.Version + ' ready=' + $readyRestore)
        Add-RhInstalledChecks -Checks $checks -State $afterRestore -Prefix 'RESTORE' -ExpectedVersion $package.Version -ExpectedKind $package.Kind
        Add-RhUpgradeResidueChecks -Checks $checks -Before $afterDowngrade -After $afterRestore -Prefix 'RESTORE' -ExpectedVersion $package.Version -ExpectedKind $package.Kind
        Get-UserDataPreservationChecks -Checks $checks -Before $baseline -After $afterRestore -Prefix 'RESTORE'
        $finalState = $afterRestore
      } else {
        Add-RhCheck -Checks $checks -Id 'RESTORE' -Area 'Downgrade' -Description 'Current package is re-installed after the downgrade check' -Status 'SKIP' -Detail '-SkipRestore was set; the older version remains installed'
        $notes.Add('-SkipRestore was set: after the NSIS downgrade the older version remains installed.')
        $finalState = $afterDowngrade
      }
    }
  } else {
    Add-RhCheck -Checks $checks -Id 'DOWNGRADE' -Area 'Downgrade' -Description 'Downgrade to an older package was exercised' -Status 'SKIP' -Detail 'No older same-kind package was found under artifacts/win and -PreviousPackagePath was not provided; downgrade was not exercised.'
    $notes.Add('Downgrade was NOT exercised: no older package is available in artifacts/win (only 0.1.0 exists) and -PreviousPackagePath was not provided. MSI MajorUpgrade is configured to block downgrades; NSIS overwrites. Re-run with an older package to produce real downgrade evidence.')
    Add-RhCheck -Checks $checks -Id 'RESTORE' -Area 'Downgrade' -Description 'Current package is re-installed after a downgrade attempt' -Status 'SKIP' -Detail 'no downgrade was attempted'
  }

  # Final state checks
  Add-RhCheck -Checks $checks -Id 'FINAL-VERSION' -Area 'Final' -Description 'Final installed version is the target package version' -Status $(if ($finalState.Version -eq $package.Version) { 'PASS' } else { 'FAIL' }) -Detail ('expected=' + $package.Version + ' actual=' + $finalState.Version)
  Add-RhCheck -Checks $checks -Id 'FINAL-SERVICE' -Area 'Final' -Description 'RenameHubAgent is running in the final state' -Status $(if ($finalState.Service.Status -eq 'Running') { 'PASS' } else { 'FAIL' }) -Detail ('status=' + $finalState.Service.Status)
  Add-RhCheck -Checks $checks -Id 'FINAL-HUB-HEALTH' -Area 'Final' -Description 'Local Hub is healthy in the final state' -Status $(if ($finalState.HubHealth.Ok) { 'PASS' } else { 'FAIL' }) -Detail ('ok=' + $finalState.HubHealth.Ok + ' version=' + $finalState.HubHealth.Version + ' error=' + $finalState.HubHealth.Error)
  Add-RhCheck -Checks $checks -Id 'FINAL-UNINSTALL-ENTRIES' -Area 'Final' -Description 'Final state has exactly one RenameHub uninstall entry' -Status $(if (@($finalState.UninstallEntries).Count -eq 1) { 'PASS' } else { 'FAIL' }) -Detail ('count=' + @($finalState.UninstallEntries).Count)
  $data['FinalVersion'] = $finalState.Version
  $data['FinalState'] = [pscustomobject]@{
    Version = $finalState.Version
    Kind = $finalState.Kind
    InstallDir = $finalState.InstallDir
    ServiceStatus = $finalState.Service.Status
    HubHealthOk = $finalState.HubHealth.Ok
    HubVersion = $finalState.HubHealth.Version
  }
} catch {
  $message = $_.Exception.Message
  Write-RhError $message
  Add-RhCheck -Checks $checks -Id 'RUN-ERROR' -Area 'Run' -Description 'Verification run completed without an unexpected error' -Status 'FAIL' -Detail ($message + ' @ ' + $_.ScriptStackTrace)
  $notes.Add('The run stopped with an error: ' + $message)
} finally {
  $counts = Get-RhCheckCounts -Checks $checks
  if ($counts.FAIL -gt 0) {
    $hasFailure = $true
  }
  if ($evidence) {
    $notesList = @($notes)
    if ($package) {
      $notesList += ('Target package: ' + $package.Path + ' (kind=' + $package.Kind + ', version=' + $package.Version + ', sha256=' + $package.Sha256 + ', checksumMatch=' + [string]$package.ChecksumMatch + ')')
    }
    if ($previousPackage) {
      $notesList += ('Previous package: ' + $previousPackage.Path + ' (kind=' + $previousPackage.Kind + ', version=' + $previousPackage.Version + ', source=' + $previousSource + ')')
    } else {
      $notesList += 'No previous (older) package was available; the downgrade step was skipped and is reported as SKIP, not PASS.'
    }
    $notesList += 'MSI uses MajorUpgrade with DowngradeErrorMessage, so installing an older MSI over a newer one is expected to fail with 1603/1638 and leave the newer version installed. NSIS has no version guard and overwrites the installation; the script restores the target package unless -SkipRestore is set.'
    $notesList += 'Same-version MSI reinstall is a maintenance/repair install (REINSTALL=ALL REINSTALLMODE=vomus), not a true version-to-version upgrade; a real upgrade requires a package with a higher version.'
    $notesList += 'Install/uninstall actions stop and restart RenameHubAgent and briefly interrupt the Local Hub on port 18420; the Go control plane on 18081 and user data directories are not touched.'
    $notesList += 'This evidence is a local development verification artifact; it is not an AcceptanceHub signature or a substitute for independent acceptance. Windows 10 22H2 was not available for this run.'
    $summaryPath = Join-Path $evidence 'summary.md'
    $resultPath = Join-Path $evidence 'result.json'
    Write-RhSummaryMarkdown -Path $summaryPath -Title 'RenameHub upgrade/downgrade verification (DEP-009)' -Environment $environment -Checks $checks -Notes $notesList -Metadata $metadata
    Save-RhResultJson -Path $resultPath -Title 'RenameHub upgrade/downgrade verification (DEP-009)' -Mode 'UpgradeDowngrade' -Environment $environment -Checks $checks -Data $data -Notes $notesList
    Write-RhSection 'Result'
    Write-RhInfo ('  Overall : ' + $(if ($hasFailure) { 'FAIL' } else { 'PASS' }) + ' (' + $counts.PASS + ' PASS / ' + $counts.FAIL + ' FAIL / ' + $counts.WARN + ' WARN / ' + $counts.SKIP + ' SKIP / ' + $counts.INFO + ' INFO)')
    Write-RhInfo ('  Evidence: ' + $evidence)
    Write-RhInfo ('  Summary : ' + $summaryPath)
    Write-RhInfo ('  Result  : ' + $resultPath)
    foreach ($check in $checks) {
      if ($check.Status -eq 'FAIL') {
        Write-RhError ('  ' + $check.Id + ': ' + $check.Description + ' - ' + $check.Detail)
      }
    }
  }
}

if ($hasFailure) {
  exit 1
}
exit $exitCode
