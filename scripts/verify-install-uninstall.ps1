<#
.SYNOPSIS
  Collects RenameHub install / uninstall evidence and optionally drives a
  gated install and/or uninstall run.

.DESCRIPTION
  Default mode is Collect: read-only. It writes a timestamped evidence folder
  under artifacts/release/install-verification/<timestamp>/ containing service,
  SCM, context-menu, registry, process, Hub health, file/version, log and
  event-log snapshots plus result.json and summary.md.

  Destructive modes (Install, Uninstall, InstallThenUninstall) require BOTH
  -ConfirmDestructive and an elevated PowerShell window. They stop and start
  the RenameHubAgent service and therefore briefly interrupt the Local Hub on
  port 18420 (default). They do not touch the Go control plane on 18081 and
  they never delete user data (%APPDATA%\RenameHub, %LOCALAPPDATA%\RenameHub\data,
  C:\ProgramData\RenameHub\service are preserved by design).

  Use -DryRun to print the plan and the current state without changing anything.

  Examples:
    # Read-only evidence snapshot of the current machine (safe at any time)
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-uninstall.ps1

    # Plan a clean install -> verify -> uninstall -> verify run
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-uninstall.ps1 -Mode InstallThenUninstall -PackagePath .\artifacts\win\RenameHub-0.1.0.msi -DryRun

    # Execute it (elevated PowerShell; destructive)
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-uninstall.ps1 -Mode InstallThenUninstall -PackagePath .\artifacts\win\RenameHub-0.1.0.msi -ConfirmDestructive

.NOTES
  ASCII-only so Windows PowerShell 5.1 reads it consistently on any code page.
  Requires Windows PowerShell 5.1 or later and administrator rights for
  destructive modes. Evidence never contains tokens, passwords or cookies.
#>
[CmdletBinding()]
param(
  [ValidateSet('Collect', 'Install', 'Uninstall', 'InstallThenUninstall')]
  [string]$Mode = 'Collect',
  [string]$PackagePath = '',
  [ValidateSet('Auto', 'Nsis', 'Msi')]
  [string]$PackageKind = 'Auto',
  [string]$InstallDir = '',
  [string]$EvidenceDir = '',
  [int]$HubPort = 18420,
  [int]$TimeoutSeconds = 240,
  [switch]$ConfirmDestructive,
  [switch]$DryRun,
  [switch]$SkipPreUninstall,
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

$repoRoot = Get-RhRepoRoot
$environment = Get-RhEnvironmentInfo -HubPort $HubPort
$checks = New-RhCheckList
$notes = New-Object System.Collections.Generic.List[string]
$data = [ordered]@{}
$metadata = [ordered]@{
  Mode = $Mode
  Package = $PackagePath
  PackageKind = $PackageKind
  RequestedInstallDir = $InstallDir
  HubPort = $HubPort
}
$exitCode = 0
$evidence = ''
$package = $null
$preState = $null
$targetInstallDir = ''
$hasFailure = $false

Write-RhSection ('RenameHub install/uninstall verification: mode=' + $Mode + ', dryRun=' + $DryRun)
Write-RhInfo ('  Machine: ' + $environment.ComputerName + ' / ' + $environment.OsCaption + ' ' + $environment.OsVersion + ' (build ' + $environment.OsBuild + ')')
Write-RhInfo ('  PowerShell: ' + $environment.PowerShellVersion + ' admin=' + $environment.IsAdministrator)
Write-RhInfo ('  Repo: ' + $environment.RepoRoot + ' VERSION=' + $environment.RepoVersion + ' git=' + $environment.GitCommit + ' dirty=' + $environment.GitDirtyFiles)

# ---------------------------------------------------------------------------
# Package / precondition validation
# ---------------------------------------------------------------------------
$needsPackage = ($Mode -eq 'Install') -or ($Mode -eq 'InstallThenUninstall')
if ($needsPackage) {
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
  } elseif (-not $DryRun) {
    Stop-WithPreconditionError ('-PackagePath is required for mode ' + $Mode + '.')
  }
}

if (-not $DryRun) {
  if ($Mode -ne 'Collect') {
    if (-not $ConfirmDestructive) {
      Stop-WithPreconditionError ('Mode ' + $Mode + ' stops/starts the RenameHubAgent service and interrupts the Local Hub. Re-run with -ConfirmDestructive (or use -DryRun first).')
    }
    if (-not $environment.IsAdministrator) {
      Stop-WithPreconditionError ('Mode ' + $Mode + ' requires an elevated PowerShell window (Run as administrator).')
    }
  }
  $evidence = Resolve-RhEvidenceDirectory -RootName 'install-verification' -Requested $EvidenceDir
  $metadata['EvidenceDir'] = $evidence
  Write-RhInfo ('  Evidence: ' + $evidence)
}

# ---------------------------------------------------------------------------
# Dry run: print plan and current state, change nothing
# ---------------------------------------------------------------------------
if ($DryRun) {
  Write-RhSection 'DRY RUN - no files, services, registry keys or packages will be changed'
  $state = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub -SkipEventLog
  Write-RhSection 'Current state'
  Write-StateSummary -State $state -Port $HubPort
  Write-RhSection 'Planned steps'
  $planned = New-Object System.Collections.Generic.List[string]
  if ($Mode -eq 'Collect') {
    $planned.Add('Collect read-only evidence into artifacts/release/install-verification/<timestamp>/ (or -EvidenceDir).')
  } else {
    if ($Mode -eq 'Install' -or $Mode -eq 'InstallThenUninstall') {
      if ($state.Installed -and -not $SkipPreUninstall) {
        $planned.Add('Uninstall the existing RenameHub installation (' + $state.Kind + ', ' + $state.InstallDir + ') and wait for cleanup.')
      } elseif ($state.Installed) {
        $planned.Add('Skip pre-uninstall (-SkipPreUninstall): install over the existing installation.')
      }
      $planned.Add('Install ' + $(if ($package) { $package.FileName + ' (' + $package.Kind + ', version ' + $package.Version + ')' } else { '<-PackagePath required>' }) + ' silently.')
      $planned.Add('Wait for RenameHubAgent to be running and the Local Hub health endpoint on port ' + $HubPort + ' to respond.')
      $planned.Add('Verify service/SCM, context menu, AppPath, versions, Hub health and residue; save after-install evidence.')
    }
    if ($Mode -eq 'Uninstall' -or $Mode -eq 'InstallThenUninstall') {
      $planned.Add('Uninstall RenameHub (' + $state.Kind + '), wait for service removal and file cleanup.')
      $planned.Add('Verify service, SCM key, uninstall entry, context menu, AppPath, shortcuts, install directory and user data preservation; save after-uninstall evidence.')
    }
    $planned.Add('Write result.json and summary.md into the evidence directory.')
  }
  foreach ($step in $planned) {
    Write-RhInfo ('  - ' + $step)
  }
  Write-RhInfo ''
  Write-RhInfo 'Dry run complete. Re-run without -DryRun to execute (destructive modes also need -ConfirmDestructive).'
  exit 0
}

# ---------------------------------------------------------------------------
# Helpers shared by the destructive flows
# ---------------------------------------------------------------------------
function Invoke-PreUninstallIfNeeded {
  param([object]$State, [string]$LogPath)
  if (-not $State.Installed) {
    return $null
  }
  Write-RhSection 'Uninstalling existing RenameHub before clean install'
  $result = Uninstall-RhCurrentInstallation -State $State -LogPath $LogPath -TimeoutSeconds $TimeoutSeconds
  Write-RhInfo ('  kind=' + $result.Kind + ' exit=' + $result.ExitCode + ' success=' + $result.Success + ' duration=' + $result.DurationSeconds + 's')
  [void](Wait-RhUninstallClean -InstallDir $State.InstallDir -TimeoutSeconds $TimeoutSeconds)
  return $result
}

function Invoke-InstallAndVerify {
  param([object]$Before, [string]$Label)
  Write-RhSection ('Installing ' + $package.FileName)
  $installLog = Join-Path $evidence 'install-msi.log'
  $installResult = Install-RhPackage -Package $package -InstallDir $InstallDir -LogPath $installLog -Reinstall:$false
  Write-RhInfo ('  kind=' + $installResult.Kind + ' exit=' + $installResult.ExitCode + ' success=' + $installResult.Success + ' duration=' + $installResult.DurationSeconds + 's')
  if ($installResult.Note) {
    Write-RhInfo ('  note=' + $installResult.Note)
  }
  Add-RhCheck -Checks $checks -Id ($Label + '-EXIT') -Area 'Install' -Description 'Installer exited successfully' -Status $(if ($installResult.Success) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $installResult.ExitCode + ' kind=' + $installResult.Kind + ' duration=' + $installResult.DurationSeconds + 's ' + $installResult.Note)

  $quickState = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub -SkipEventLog
  $installDirActual = $quickState.InstallDir
  if ($InstallDir -and ($installDirActual.TrimEnd('\') -ne $InstallDir.TrimEnd('\'))) {
    Add-RhCheck -Checks $checks -Id ($Label + '-INSTALLDIR') -Area 'Install' -Description 'Installed directory matches -InstallDir' -Status 'FAIL' -Detail ('requested=' + $InstallDir + ' actual=' + $installDirActual)
  } elseif ($InstallDir) {
    Add-RhCheck -Checks $checks -Id ($Label + '-INSTALLDIR') -Area 'Install' -Description 'Installed directory matches -InstallDir' -Status 'PASS' -Detail ('dir=' + $installDirActual)
  }
  $ready = Wait-RhInstallReady -InstallDir $installDirActual -HubPort $HubPort -TimeoutSeconds $TimeoutSeconds
  Add-RhCheck -Checks $checks -Id ($Label + '-READY') -Area 'Hub' -Description 'Service is running and the Local Hub becomes healthy within the timeout' -Status $(if ($ready) { 'PASS' } else { 'FAIL' }) -Detail ('timeout=' + $TimeoutSeconds + 's installDir=' + $installDirActual)

  $after = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub:$SkipIsolatedHub -SkipEventLog:$SkipEventLog
  $null = Save-RhStateEvidence -Directory $evidence -Label 'after-install' -State $after
  Add-RhInstalledChecks -Checks $checks -State $after -Prefix $Label -ExpectedVersion $package.Version -ExpectedKind $package.Kind
  Add-RhUpgradeResidueChecks -Checks $checks -Before $Before -After $after -Prefix $Label -ExpectedVersion $package.Version -ExpectedKind $package.Kind
  return [pscustomobject]@{
    InstallResult = $installResult
    After = $after
    Ready = $ready
  }
}

function Invoke-UninstallAndVerify {
  param([object]$Before, [string]$Label, [string]$LogPath)
  Write-RhSection 'Uninstalling RenameHub'
  $uninstallResult = Uninstall-RhCurrentInstallation -State $Before -LogPath $LogPath -TimeoutSeconds $TimeoutSeconds
  Write-RhInfo ('  kind=' + $uninstallResult.Kind + ' exit=' + $uninstallResult.ExitCode + ' success=' + $uninstallResult.Success + ' duration=' + $uninstallResult.DurationSeconds + 's')
  if ($uninstallResult.Note) {
    Write-RhInfo ('  note=' + $uninstallResult.Note)
  }
  Add-RhCheck -Checks $checks -Id ($Label + '-EXIT') -Area 'Uninstall' -Description 'Uninstaller exited successfully' -Status $(if ($uninstallResult.Success) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $uninstallResult.ExitCode + ' kind=' + $uninstallResult.Kind + ' duration=' + $uninstallResult.DurationSeconds + 's ' + $uninstallResult.Note)
  $clean = Wait-RhUninstallClean -InstallDir $Before.InstallDir -TimeoutSeconds $TimeoutSeconds
  Add-RhCheck -Checks $checks -Id ($Label + '-CLEAN-WAIT') -Area 'Uninstall' -Description 'Service and RenameHub.exe disappear within the timeout' -Status $(if ($clean) { 'PASS' } else { 'FAIL' }) -Detail ('timeout=' + $TimeoutSeconds + 's installDir=' + $Before.InstallDir)

  $after = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub:$SkipIsolatedHub -SkipEventLog:$SkipEventLog
  $null = Save-RhStateEvidence -Directory $evidence -Label 'after-uninstall' -State $after
  Add-RhUninstalledChecks -Checks $checks -State $after -Baseline $Before -Prefix $Label
  return [pscustomobject]@{
    UninstallResult = $uninstallResult
    After = $after
    Clean = $clean
  }
}

# ---------------------------------------------------------------------------
# Execute
# ---------------------------------------------------------------------------
try {
  $preState = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub:$SkipIsolatedHub -SkipEventLog:$SkipEventLog
  $null = Save-RhStateEvidence -Directory $evidence -Label 'pre' -State $preState

  if ($Mode -eq 'Collect') {
    Write-RhSection 'Collecting current state (read-only)'
    Write-StateSummary -State $preState -Port $HubPort
    if ($preState.Installed) {
      Add-RhInstalledChecks -Checks $checks -State $preState -Prefix 'CURRENT'
    } else {
      Add-RhUninstalledChecks -Checks $checks -State $preState -Baseline $null -Prefix 'CURRENT'
    }
    $notes.Add('Collect mode is read-only: no installer, uninstaller, service or registry change was performed.')
  } elseif ($Mode -eq 'Install') {
    Write-RhSection 'Mode Install: existing installation check'
    Write-StateSummary -State $preState -Port $HubPort
    if ($preState.Installed) {
      if ($SkipPreUninstall) {
        $notes.Add('-SkipPreUninstall was set: the new package is installed over the existing installation; cross-kind residue checks may fail.')
        $data['PreUninstall'] = 'skipped (-SkipPreUninstall)'
      } else {
        $preUninstall = Invoke-PreUninstallIfNeeded -State $preState -LogPath (Join-Path $evidence 'pre-uninstall-msi.log')
        $data['PreUninstall'] = $preUninstall
        $afterPre = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub:$SkipIsolatedHub -SkipEventLog:$SkipEventLog
        $null = Save-RhStateEvidence -Directory $evidence -Label 'pre-uninstall' -State $afterPre
        Add-RhUninstalledChecks -Checks $checks -State $afterPre -Baseline $preState -Prefix 'PRE-UNINSTALL'
      }
    } else {
      $notes.Add('No existing RenameHub installation was present before the install run.')
    }
    $installFlow = Invoke-InstallAndVerify -Before $preState -Label 'INSTALL'
    $data['Install'] = $installFlow.InstallResult
    $data['AfterInstallVersion'] = $installFlow.After.Version
  } elseif ($Mode -eq 'Uninstall') {
    if (-not $preState.Installed) {
      Stop-WithPreconditionError 'Mode Uninstall requires an installed RenameHub; none was detected.'
    }
    Write-RhSection 'Mode Uninstall: uninstall current installation'
    Write-StateSummary -State $preState -Port $HubPort
    $uninstallFlow = Invoke-UninstallAndVerify -Before $preState -Label 'UNINSTALL' -LogPath (Join-Path $evidence 'uninstall-msi.log')
    $data['Uninstall'] = $uninstallFlow.UninstallResult
  } elseif ($Mode -eq 'InstallThenUninstall') {
    Write-RhSection 'Mode InstallThenUninstall: prepare clean install'
    Write-StateSummary -State $preState -Port $HubPort
    if ($preState.Installed) {
      if ($SkipPreUninstall) {
        $notes.Add('-SkipPreUninstall was set: the new package is installed over the existing installation; cross-kind residue checks may fail.')
        $data['PreUninstall'] = 'skipped (-SkipPreUninstall)'
      } else {
        $preUninstall = Invoke-PreUninstallIfNeeded -State $preState -LogPath (Join-Path $evidence 'pre-uninstall-msi.log')
        $data['PreUninstall'] = $preUninstall
        $afterPre = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub:$SkipIsolatedHub -SkipEventLog:$SkipEventLog
        $null = Save-RhStateEvidence -Directory $evidence -Label 'pre-uninstall' -State $afterPre
        Add-RhUninstalledChecks -Checks $checks -State $afterPre -Baseline $preState -Prefix 'PRE-UNINSTALL'
      }
    } else {
      $notes.Add('No existing RenameHub installation was present before the install run.')
    }
    $installFlow = Invoke-InstallAndVerify -Before $preState -Label 'INSTALL'
    $data['Install'] = $installFlow.InstallResult
    $data['AfterInstallVersion'] = $installFlow.After.Version
    $uninstallFlow = Invoke-UninstallAndVerify -Before $installFlow.After -Label 'UNINSTALL' -LogPath (Join-Path $evidence 'uninstall-msi.log')
    $data['Uninstall'] = $uninstallFlow.UninstallResult
  }
} catch {
  $message = $_.Exception.Message
  Write-RhError $message
  Add-RhCheck -Checks $checks -Id 'RUN-ERROR' -Area 'Run' -Description 'Verification run completed without an unexpected error' -Status 'FAIL' -Detail $message
  $notes.Add('The run stopped with an error: ' + $message)
} finally {
  $counts = Get-RhCheckCounts -Checks $checks
  if ($counts.FAIL -gt 0) {
    $hasFailure = $true
  }
  if ($evidence) {
    $notesList = @($notes)
    if ($package) {
      $notesList += ('Package: ' + $package.Path + ' (kind=' + $package.Kind + ', version=' + $package.Version + ', sha256=' + $package.Sha256 + ', checksumMatch=' + [string]$package.ChecksumMatch + ')')
    }
    $notesList += 'Install/uninstall actions stop and restart RenameHubAgent and briefly interrupt the Local Hub on port ' + $HubPort + '; the Go control plane on 18081 and user data directories are not touched.'
    $notesList += 'User data (%APPDATA%\RenameHub, %LOCALAPPDATA%\RenameHub\data, C:\ProgramData\RenameHub\service) is intentionally preserved by the uninstaller and is only checked for preservation, not deleted.'
    $notesList += 'This evidence is a local development verification artifact; it is not an AcceptanceHub signature or a substitute for independent acceptance.'
    $summaryPath = Join-Path $evidence 'summary.md'
    $resultPath = Join-Path $evidence 'result.json'
    Write-RhSummaryMarkdown -Path $summaryPath -Title ('RenameHub install/uninstall verification (' + $Mode + ')') -Environment $environment -Checks $checks -Notes $notesList -Metadata $metadata
    Save-RhResultJson -Path $resultPath -Title ('RenameHub install/uninstall verification (' + $Mode + ')') -Mode $Mode -Environment $environment -Checks $checks -Data $data -Notes $notesList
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
