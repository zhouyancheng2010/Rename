#requires -Version 5.1
<#
.SYNOPSIS
  Cross-version upgrade / downgrade verification for RenameHub (DEP-009).

.DESCRIPTION
  Runs a real version-to-version matrix between an older TEST-ONLY package
  and the current candidate packages:

    1. MSI upgrade:      clean -> old MSI 0.0.9-old-test -> target MSI 0.1.0
    2. MSI downgrade:    target MSI 0.1.0 -> old MSI 0.0.9-old-test (expected
                         to be blocked by MajorUpgrade; 0.1.0 stays installed)
    3. NSIS upgrade:     clean -> old NSIS 0.0.9-old-test -> target NSIS 0.1.0
    4. NSIS downgrade:   target NSIS 0.1.0 -> old NSIS 0.0.9-old-test
                         (NSIS has no version guard and overwrites), then
                         restore the target NSIS package
    5. Final state:      target NSIS installed, RenameHubAgent running,
                         Local Hub healthy on the Hub port, one uninstall
                         entry, control plane on 18081 still reachable.

  The older package is built from commit 76432bb with VERSION=0.0.9 and the
  "-old-test" build label; it is a test fixture only and must never be placed
  in artifacts/win or treated as a release candidate.

  The script never stops or starts the Go control plane on 18081 and never
  deletes user data. RenameHubAgent and the Local Hub on the Hub port are
  briefly interrupted by design.

  Safe by default: without -Execute it only prints the current state and the
  planned scenarios (same as -DryRun). With -Execute it performs destructive
  uninstall/install steps and requires an elevated PowerShell window.

.NOTES
  ASCII-only so Windows PowerShell 5.1 reads it consistently on any code page.
  Current packages are unsigned test builds; the result is local development
  evidence and is not an AcceptanceHub verification or signature.
#>
[CmdletBinding()]
param(
  [string]$TargetMsi = '',
  [string]$TargetNsis = '',
  [string]$OldMsi = '',
  [string]$OldNsis = '',
  [string]$TargetVersion = '0.1.0',
  [string]$OldVersion = '0.0.9',
  [string]$EvidenceDir = '',
  [int]$HubPort = 18420,
  [int]$TimeoutSeconds = 300,
  [switch]$Execute,
  [switch]$DryRun,
  [switch]$SkipIsolatedHub,
  [switch]$SkipEventLog
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'install-verify-common.ps1')

$script:HubPort = $HubPort
$script:TimeoutSeconds = $TimeoutSeconds
$script:SkipIsolatedHub = [bool]$SkipIsolatedHub
$script:SkipEventLog = [bool]$SkipEventLog
$script:RunDir = ''
$script:TargetVersion = $TargetVersion
$script:OldVersion = $OldVersion

function Stop-CvPrecondition {
  param([string]$Message)
  Write-RhError $Message
  exit 2
}

function Get-CvState {
  return Get-RhInstallState -HubPort $script:HubPort -SkipIsolatedHub:$script:SkipIsolatedHub -SkipEventLog:$script:SkipEventLog
}

function Save-CvState {
  param([object]$Scenario, [string]$Label, [object]$State)
  $null = Save-RhStateEvidence -Directory $Scenario.Dir -Label $Label -State $State
}

function New-CvScenario {
  param([string]$Name, [string]$Title)
  $dir = Join-Path $script:RunDir $Name
  New-Item -ItemType Directory -Force -Path $dir | Out-Null
  return [pscustomobject]@{
    Name = $Name
    Title = $Title
    Dir = $dir
    Checks = (New-RhCheckList)
    Notes = (New-Object System.Collections.Generic.List[string])
    Data = [ordered]@{}
  }
}

function Save-CvScenario {
  param([object]$Scenario, [object]$Environment, [object]$Metadata)
  $notes = @($Scenario.Notes)
  $meta = [ordered]@{ Scenario = $Scenario.Name; RunDir = $script:RunDir }
  if ($Metadata) {
    foreach ($key in $Metadata.Keys) {
      $meta[[string]$key] = [string]$Metadata[$key]
    }
  }
  Write-RhSummaryMarkdown -Path (Join-Path $Scenario.Dir 'summary.md') -Title $Scenario.Title -Environment $Environment -Checks $Scenario.Checks -Notes $notes -Metadata $meta
  Save-RhResultJson -Path (Join-Path $Scenario.Dir 'result.json') -Title $Scenario.Title -Mode 'CrossVersion' -Environment $Environment -Checks $Scenario.Checks -Data $Scenario.Data -Notes $notes
  $counts = Get-RhCheckCounts -Checks $Scenario.Checks
  return [pscustomobject]@{
    Name = $Scenario.Name
    Title = $Scenario.Title
    Dir = $Scenario.Dir
    Counts = $counts
    Overall = $(if ($counts.FAIL -gt 0) { 'FAIL' } else { 'PASS' })
  }
}

function Add-CvUserDataChecks {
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

function Get-CvKeyHash {
  param([object]$State, [string]$Label)
  foreach ($item in @($State.KeyFiles)) {
    if ($item.Label -eq $Label) {
      return [string]$item.Sha256
    }
  }
  return ''
}

function Invoke-CvUninstall {
  param(
    [object]$Baseline,
    [string]$Prefix,
    [object]$Scenario,
    [string]$LogName
  )
  if (-not $Baseline.Installed) {
    Add-RhCheck -Checks $Scenario.Checks -Id ($Prefix + '-UNINSTALL') -Area 'Uninstall' -Description 'Existing installation was uninstalled before the clean install' -Status 'SKIP' -Detail 'no existing installation was present'
    return $Baseline
  }
  $log = ''
  if ($Baseline.Kind -eq 'Msi') {
    $log = Join-Path $Scenario.Dir $LogName
  }
  $result = Uninstall-RhCurrentInstallation -State $Baseline -LogPath $log -TimeoutSeconds $script:TimeoutSeconds
  $Scenario.Data[$Prefix + 'Uninstall'] = $result
  Add-RhCheck -Checks $Scenario.Checks -Id ($Prefix + '-UNINSTALL-EXIT') -Area 'Uninstall' -Description ('Existing ' + $Baseline.Kind + ' installation uninstalled successfully') -Status $(if ($result.Success) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $result.ExitCode + ' kind=' + $result.Kind + ' duration=' + $result.DurationSeconds + 's ' + $result.Note)
  $clean = Wait-RhUninstallClean -InstallDir $Baseline.InstallDir -TimeoutSeconds $script:TimeoutSeconds
  Add-RhCheck -Checks $Scenario.Checks -Id ($Prefix + '-UNINSTALL-CLEAN') -Area 'Uninstall' -Description 'Service and RenameHub.exe disappear within the timeout' -Status $(if ($clean) { 'PASS' } else { 'FAIL' }) -Detail ('timeout=' + $script:TimeoutSeconds + 's installDir=' + $Baseline.InstallDir)
  $after = Get-CvState
  Save-CvState -Scenario $Scenario -Label ($Prefix + '-after-uninstall') -State $after
  Add-RhUninstalledChecks -Checks $Scenario.Checks -State $after -Baseline $Baseline -Prefix $Prefix
  return $after
}

function Invoke-CvInstall {
  param(
    [object]$Package,
    [string]$ExpectedVersion,
    [string]$ExpectedKind,
    [string]$Prefix,
    [object]$Scenario,
    [object]$Baseline,
    [string]$LogName
  )
  $log = ''
  if ($Package.Kind -eq 'Msi') {
    $log = Join-Path $Scenario.Dir $LogName
  }
  $result = Install-RhPackage -Package $Package -LogPath $log
  $Scenario.Data[$Prefix + 'Install'] = $result
  Add-RhCheck -Checks $Scenario.Checks -Id ($Prefix + '-INSTALL-EXIT') -Area 'Install' -Description ('Installing ' + $Package.FileName + ' exited successfully') -Status $(if ($result.Success) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $result.ExitCode + ' kind=' + $result.Kind + ' duration=' + $result.DurationSeconds + 's ' + $result.Note)
  if (-not $result.Success) {
    $afterFailure = Get-CvState
    Save-CvState -Scenario $Scenario -Label ($Prefix + '-after-failed-install') -State $afterFailure
    return $null
  }
  $quick = Get-CvState
  $ready = Wait-RhInstallReady -InstallDir $quick.InstallDir -HubPort $script:HubPort -TimeoutSeconds $script:TimeoutSeconds
  Add-RhCheck -Checks $Scenario.Checks -Id ($Prefix + '-READY') -Area 'Hub' -Description 'Service is running and the Local Hub becomes healthy within the timeout' -Status $(if ($ready) { 'PASS' } else { 'FAIL' }) -Detail ('timeout=' + $script:TimeoutSeconds + 's installDir=' + $quick.InstallDir)
  $state = Get-CvState
  Save-CvState -Scenario $Scenario -Label ($Prefix + '-state') -State $state
  Add-RhInstalledChecks -Checks $Scenario.Checks -State $state -Prefix $Prefix -ExpectedVersion $ExpectedVersion -ExpectedKind $ExpectedKind
  if ($Baseline) {
    Add-RhUpgradeResidueChecks -Checks $Scenario.Checks -Before $Baseline -After $state -Prefix $Prefix -ExpectedVersion $ExpectedVersion -ExpectedKind $ExpectedKind
    Add-CvUserDataChecks -Checks $Scenario.Checks -Before $Baseline -After $state -Prefix $Prefix
  }
  return $state
}

function Add-CvOldSourceChecks {
  param([object]$Scenario, [object]$State, [string]$Prefix)
  if (-not $State) {
    return
  }
  $commit = [string]$State.HubHealth.GitCommit
  Add-RhCheck -Checks $Scenario.Checks -Id ($Prefix + '-OLD-SOURCE-COMMIT') -Area 'Version' -Description 'Old test package Hub reports commit 76432bb (built from the old worktree)' -Status $(if ($commit -eq '76432bb') { 'PASS' } else { 'FAIL' }) -Detail ('git_commit=' + $commit + ' hubVersion=' + $State.HubHealth.Version)
  $versionOutput = [string]$State.HubVersionOutput
  Add-RhCheck -Checks $Scenario.Checks -Id ($Prefix + '-OLD-HUB-BINARY-VERSION') -Area 'Version' -Description 'Installed old rh-hub.exe reports the 0.0.9 test version' -Status $(if ($versionOutput -match ('RenameHub ' + [regex]::Escape($script:OldVersion))) { 'PASS' } else { 'FAIL' }) -Detail ('output=' + $versionOutput)
}

function Add-CvFileReplacementChecks {
  param(
    [object]$Scenario,
    [object]$Before,
    [object]$After,
    [string]$Prefix
  )
  if (-not $Before -or -not $After) {
    return
  }
  foreach ($label in @('resources\hub\rh-hub.exe', 'RenameHubShellExt.dll', 'resources\app\package.json')) {
    $beforeHash = Get-CvKeyHash -State $Before -Label $label
    $afterHash = Get-CvKeyHash -State $After -Label $label
    $changed = ($beforeHash -ne '') -and ($afterHash -ne '') -and ($beforeHash -ne $afterHash)
    Add-RhCheck -Checks $Scenario.Checks -Id ($Prefix + '-FILE-REPLACED-' + ($label -replace '[^A-Za-z0-9]', '-')) -Area 'Files' -Description ('Installed file was replaced by the target package: ' + $label) -Status $(if ($changed) { 'PASS' } else { 'FAIL' }) -Detail ('before=' + $beforeHash + ' after=' + $afterHash)
  }
}

function Get-CvControlPlaneHealth {
  $url = 'http://127.0.0.1:18081/api/v1/health'
  $status = 0
  $body = ''
  $err = ''
  try {
    $resp = Invoke-WebRequest -Uri $url -UseBasicParsing -TimeoutSec 8 -ErrorAction Stop
    $status = [int]$resp.StatusCode
    $body = [string]$resp.Content
  } catch {
    $err = $_.Exception.Message
  }
  $ok = $false
  $version = ''
  $build = ''
  if (($status -eq 200) -and $body) {
    try {
      $parsed = $body | ConvertFrom-Json
      $ok = [bool]$parsed.ok
      $version = [string]$parsed.data.version
      $build = [string]$parsed.data.build_id
    } catch {
      $err = $_.Exception.Message
    }
  }
  return [pscustomobject]@{
    Url = $url
    StatusCode = $status
    Ok = $ok
    Version = $version
    BuildId = $build
    Error = $err
  }
}

function Invoke-CvFinalState {
  param(
    [object]$TargetNsisPackage,
    [string]$TargetVersion,
    [object]$Environment
  )
  $s = New-CvScenario 'final-state' 'Final state: target NSIS installed and healthy'
  $state = Get-CvState
  Save-CvState -Scenario $s -Label 'before-final' -State $state
  $needsRestore = ($state.Version -ne $TargetVersion) -or ($state.Kind -ne 'Nsis') -or (-not $state.Service.Exists) -or ($state.Service.Status -ne 'Running') -or (-not $state.HubHealth.Ok)
  Add-RhCheck -Checks $s.Checks -Id 'FINAL-BEFORE' -Area 'Final' -Description 'State before the final restore step' -Status 'INFO' -Detail ('installed=' + $state.Installed + ' kind=' + $state.Kind + ' version=' + $state.Version + ' service=' + $state.Service.Status + ' hubOk=' + $state.HubHealth.Ok)
  if ($needsRestore) {
    $s.Notes.Add('The state before the final step was not the target NSIS installation; the script restored it.')
    $un = Invoke-CvUninstall -Baseline $state -Prefix 'FINAL-PRE' -Scenario $s -LogName 'final-pre-uninstall-msi.log'
    $installed = Invoke-CvInstall -Package $TargetNsisPackage -ExpectedVersion $TargetVersion -ExpectedKind 'Nsis' -Prefix 'FINAL-INSTALL' -Scenario $s -Baseline $un -LogName ''
    if (-not $installed) {
      $s.Notes.Add('Final restore install failed; the final state checks below reflect the actual state.')
    }
  } else {
    Add-RhCheck -Checks $s.Checks -Id 'FINAL-RESTORE' -Area 'Final' -Description 'Target NSIS was already installed; no restore was needed' -Status 'SKIP' -Detail 'state already matched the target NSIS installation'
  }
  $final = Get-CvState
  Save-CvState -Scenario $s -Label 'final' -State $final
  Add-RhInstalledChecks -Checks $s.Checks -State $final -Prefix 'FINAL' -ExpectedVersion $TargetVersion -ExpectedKind 'Nsis'
  Add-RhCheck -Checks $s.Checks -Id 'FINAL-KIND-NSIS' -Area 'Final' -Description 'Final installation is the target NSIS package' -Status $(if (($final.Kind -eq 'Nsis') -and ($final.Version -eq $TargetVersion)) { 'PASS' } else { 'FAIL' }) -Detail ('kind=' + $final.Kind + ' version=' + $final.Version)
  Add-RhCheck -Checks $s.Checks -Id 'FINAL-NO-MSI-ENTRY' -Area 'Final' -Description 'No MSI uninstall entry remains in the final state' -Status $(if (@($final.UninstallEntries | Where-Object { $_.WindowsInstaller -eq 1 }).Count -eq 0) { 'PASS' } else { 'FAIL' }) -Detail ('entries=' + (($final.UninstallEntries | ForEach-Object { $_.KeyName + '(' + $_.DisplayVersion + ')' }) -join ','))
  $cp = Get-CvControlPlaneHealth
  Add-RhCheck -Checks $s.Checks -Id 'FINAL-CONTROL-PLANE-18081' -Area 'ControlPlane' -Description 'Control plane on 18081 remains reachable (not stopped by this script)' -Status $(if ($cp.Ok) { 'PASS' } else { 'WARN' }) -Detail ('url=' + $cp.Url + ' status=' + $cp.StatusCode + ' version=' + $cp.Version + ' build=' + $cp.BuildId + ' error=' + $cp.Error)
  $s.Data['FinalState'] = [pscustomobject]@{
    Installed = $final.Installed
    Kind = $final.Kind
    Version = $final.Version
    InstallDir = $final.InstallDir
    ServiceStatus = $final.Service.Status
    HubHealthOk = $final.HubHealth.Ok
    HubVersion = $final.HubHealth.Version
    HubCommit = $final.HubHealth.GitCommit
    UninstallEntries = @($final.UninstallEntries | ForEach-Object { $_.KeyName + '(' + $_.DisplayVersion + ')' })
  }
  $s.Data['ControlPlane'] = $cp
  return $s
}

$repoRoot = Get-RhRepoRoot
if (-not $TargetMsi) { $TargetMsi = Join-Path $repoRoot ('artifacts\win\RenameHub-' + $TargetVersion + '.msi') }
if (-not $TargetNsis) { $TargetNsis = Join-Path $repoRoot ('artifacts\win\RenameHub-' + $TargetVersion + '-setup.exe') }
if (-not $OldMsi) { $OldMsi = Join-Path $repoRoot ('build\agents\round3-deploy\old-packages\RenameHub-' + $OldVersion + '-old-test.msi') }
if (-not $OldNsis) { $OldNsis = Join-Path $repoRoot ('build\agents\round3-deploy\old-packages\RenameHub-' + $OldVersion + '-old-test-setup.exe') }

if ($Execute -and $DryRun) {
  Stop-CvPrecondition '-Execute and -DryRun cannot be combined.'
}
if (-not $Execute) {
  $DryRun = $true
}

$environment = Get-RhEnvironmentInfo -HubPort $HubPort
Write-RhSection ('RenameHub cross-version upgrade/downgrade verification: execute=' + $Execute + ', dryRun=' + $DryRun)
Write-RhInfo ('  Machine: ' + $environment.ComputerName + ' / ' + $environment.OsCaption + ' ' + $environment.OsVersion + ' (build ' + $environment.OsBuild + ')')
Write-RhInfo ('  PowerShell: ' + $environment.PowerShellVersion + ' admin=' + $environment.IsAdministrator)
Write-RhInfo ('  Repo: ' + $environment.RepoRoot + ' VERSION=' + $environment.RepoVersion + ' git=' + $environment.GitCommit + ' dirty=' + $environment.GitDirtyFiles)

$targetMsiPackage = $null
$targetNsisPackage = $null
$oldMsiPackage = $null
$oldNsisPackage = $null
try {
  $targetMsiPackage = Get-RhPackageInfo -Path $TargetMsi -Kind 'Msi'
  $targetNsisPackage = Get-RhPackageInfo -Path $TargetNsis -Kind 'Nsis'
  $oldMsiPackage = Get-RhPackageInfo -Path $OldMsi -Kind 'Msi'
  $oldNsisPackage = Get-RhPackageInfo -Path $OldNsis -Kind 'Nsis'
} catch {
  Stop-CvPrecondition $_.Exception.Message
}

foreach ($pkg in @($targetMsiPackage, $targetNsisPackage, $oldMsiPackage, $oldNsisPackage)) {
  if (-not $pkg.Version) {
    Stop-CvPrecondition ('Could not determine package version from filename: ' + $pkg.FileName)
  }
  if ($null -ne $pkg.ChecksumMatch -and $pkg.ChecksumMatch -eq $false) {
    Stop-CvPrecondition ('SHA256 mismatch for ' + $pkg.FileName + ': expected ' + $pkg.ExpectedSha256 + ', actual ' + $pkg.Sha256)
  }
}
if ($targetMsiPackage.Version -ne $targetNsisPackage.Version) {
  Stop-CvPrecondition ('Target MSI version (' + $targetMsiPackage.Version + ') and target NSIS version (' + $targetNsisPackage.Version + ') differ.')
}
if ($oldMsiPackage.Version -ne $oldNsisPackage.Version) {
  Stop-CvPrecondition ('Old MSI version (' + $oldMsiPackage.Version + ') and old NSIS version (' + $oldNsisPackage.Version + ') differ.')
}
$script:TargetVersion = $targetMsiPackage.Version
$script:OldVersion = $oldMsiPackage.Version
if ([version]$script:OldVersion -ge [version]$script:TargetVersion) {
  Stop-CvPrecondition ('Old package version (' + $script:OldVersion + ') must be lower than the target version (' + $script:TargetVersion + ').')
}
if ($oldMsiPackage.FileName -notmatch '(?i)-old-test') {
  Stop-CvPrecondition ('The old MSI must carry the -old-test label (test fixture only): ' + $oldMsiPackage.FileName)
}
if ($oldNsisPackage.FileName -notmatch '(?i)-old-test') {
  Stop-CvPrecondition ('The old NSIS package must carry the -old-test label (test fixture only): ' + $oldNsisPackage.FileName)
}

$packageMetadata = [ordered]@{
  TargetVersion = $script:TargetVersion
  OldVersion = $script:OldVersion
  TargetMsi = $targetMsiPackage.Path
  TargetMsiSha256 = $targetMsiPackage.Sha256
  TargetNsis = $targetNsisPackage.Path
  TargetNsisSha256 = $targetNsisPackage.Sha256
  OldMsi = $oldMsiPackage.Path
  OldMsiSha256 = $oldMsiPackage.Sha256
  OldNsis = $oldNsisPackage.Path
  OldNsisSha256 = $oldNsisPackage.Sha256
}

if ($DryRun) {
  Write-RhSection 'DRY RUN - no files, services, registry keys or packages will be changed'
  $state = Get-CvState
  Write-RhSection 'Current state'
  Write-RhInfo ('  Installed      : ' + $state.Installed + ' (kind=' + $state.Kind + ')')
  Write-RhInfo ('  InstallDir     : ' + $state.InstallDir)
  Write-RhInfo ('  Version        : ' + $state.Version)
  Write-RhInfo ('  Service        : exists=' + $state.Service.Exists + ' status=' + $state.Service.Status)
  Write-RhInfo ('  Uninstall keys : count=' + @($state.UninstallEntries).Count)
  Write-RhInfo ('  Hub health     : ok=' + $state.HubHealth.Ok + ' version=' + $state.HubHealth.Version)
  Write-RhSection 'Planned scenarios'
  Write-RhInfo ('  Old test package (MSI)   : ' + $oldMsiPackage.FileName + ' version=' + $oldMsiPackage.Version + ' sha256=' + $oldMsiPackage.Sha256)
  Write-RhInfo ('  Old test package (NSIS)  : ' + $oldNsisPackage.FileName + ' version=' + $oldNsisPackage.Version + ' sha256=' + $oldNsisPackage.Sha256)
  Write-RhInfo ('  Target package (MSI)     : ' + $targetMsiPackage.FileName + ' version=' + $targetMsiPackage.Version + ' sha256=' + $targetMsiPackage.Sha256)
  Write-RhInfo ('  Target package (NSIS)    : ' + $targetNsisPackage.FileName + ' version=' + $targetNsisPackage.Version + ' sha256=' + $targetNsisPackage.Sha256)
  foreach ($step in @(
      'Scenario msi-upgrade: uninstall current installation -> install old 0.0.9-old-test MSI -> verify -> install target MSI over it -> verify MajorUpgrade, single uninstall entry, service/context menu/AppPath/version/Hub.',
      'Scenario msi-downgrade-blocked: on target MSI -> install old MSI -> expect MajorUpgrade to block it (nonzero) and keep the target version installed -> verify.',
      'Scenario nsis-upgrade: uninstall current installation -> install old 0.0.9-old-test NSIS -> verify -> install target NSIS over it -> verify overwrite upgrade.',
      'Scenario nsis-downgrade: on target NSIS -> install old NSIS -> verify overwrite downgrade -> restore target NSIS -> verify.',
      'Scenario final-state: verify target NSIS installed, service Running, Local Hub healthy, one uninstall entry, 18081 control plane still reachable.'
    )) {
    Write-RhInfo ('  - ' + $step)
  }
  Write-RhInfo ''
  Write-RhInfo 'Dry run complete. Re-run with -Execute to perform the destructive cross-version verification.'
  exit 0
}

if (-not $environment.IsAdministrator) {
  Stop-CvPrecondition '-Execute requires an elevated PowerShell window (Run as administrator).'
}
$script:RunDir = Resolve-RhEvidenceDirectory -RootName 'install-verification' -Requested $EvidenceDir -Suffix 'crossversion'
Write-RhInfo ('  Evidence: ' + $script:RunDir)

$scenarioResults = New-Object System.Collections.Generic.List[object]
$notes = New-Object System.Collections.Generic.List[string]
$fatalError = ''
$scenarioMetadata = [ordered]@{
  RunDir = $script:RunDir
  TargetVersion = $script:TargetVersion
  OldVersion = $script:OldVersion
  OldPackageLabel = 'old-test (test fixture only, not a release candidate)'
}

try {
  # -------------------------------------------------------------------------
  # Scenario 1: MSI upgrade (old MSI -> target MSI)
  # -------------------------------------------------------------------------
  $s1 = New-CvScenario 'msi-upgrade' 'Scenario 1: MSI 0.0.9-old-test -> 0.1.0 MajorUpgrade'
  $s1.Notes.Add('Old MSI is a TEST-ONLY 0.0.9-old-test package built from commit 76432bb; it is not a release candidate.')
  try {
    $baseline = Get-CvState
    Save-CvState -Scenario $s1 -Label 'baseline' -State $baseline
    $before = Invoke-CvUninstall -Baseline $baseline -Prefix 'S1-PRE' -Scenario $s1 -LogName 's1-pre-uninstall-msi.log'
    $oldState = Invoke-CvInstall -Package $oldMsiPackage -ExpectedVersion $script:OldVersion -ExpectedKind 'Msi' -Prefix 'S1-OLD' -Scenario $s1 -Baseline $null -LogName 's1-old-msi-install.log'
    Add-CvOldSourceChecks -Scenario $s1 -State $oldState -Prefix 'S1-OLD'
    if ($oldState) {
      $upState = Invoke-CvInstall -Package $targetMsiPackage -ExpectedVersion $script:TargetVersion -ExpectedKind 'Msi' -Prefix 'S1-UPGRADE' -Scenario $s1 -Baseline $oldState -LogName 's1-upgrade-msi-install.log'
      if ($upState) {
        $oldCode = [string]$oldState.MsiProductCode
        $newCode = [string]$upState.MsiProductCode
        Add-RhCheck -Checks $s1.Checks -Id 'S1-UPGRADE-PRODUCT-REPLACED' -Area 'Upgrade' -Description 'MSI MajorUpgrade replaced the old product code with the target product code' -Status $(if ($oldCode -and $newCode -and ($oldCode -ne $newCode)) { 'PASS' } else { 'FAIL' }) -Detail ('old=' + $oldCode + ' new=' + $newCode)
        $oldEntry = @($upState.UninstallEntries | Where-Object { $_.KeyName -eq $oldCode }).Count
        Add-RhCheck -Checks $s1.Checks -Id 'S1-UPGRADE-OLD-ENTRY-GONE' -Area 'Upgrade' -Description 'Old MSI product no longer appears in the uninstall registry' -Status $(if ($oldEntry -eq 0) { 'PASS' } else { 'FAIL' }) -Detail ('oldProductEntries=' + $oldEntry)
        Add-CvFileReplacementChecks -Scenario $s1 -Before $oldState -After $upState -Prefix 'S1-UPGRADE'
        $s1.Data['OldVersion'] = $oldState.Version
        $s1.Data['UpgradedVersion'] = $upState.Version
        $s1.Data['OldHubCommit'] = $oldState.HubHealth.GitCommit
        $s1.Data['UpgradedHubCommit'] = $upState.HubHealth.GitCommit
      }
    }
  } catch {
    Add-RhCheck -Checks $s1.Checks -Id 'S1-RUN-ERROR' -Area 'Run' -Description 'Scenario 1 completed without an unexpected error' -Status 'FAIL' -Detail ($_.Exception.Message + ' @ ' + $_.ScriptStackTrace)
    $s1.Notes.Add('Scenario 1 stopped with an error: ' + $_.Exception.Message)
  }
  $r1 = Save-CvScenario -Scenario $s1 -Environment $environment -Metadata $scenarioMetadata
  $scenarioResults.Add($r1)
  Write-RhSection ('Scenario 1 result: ' + $r1.Overall + ' (' + $r1.Counts.PASS + ' PASS / ' + $r1.Counts.FAIL + ' FAIL / ' + $r1.Counts.WARN + ' WARN / ' + $r1.Counts.SKIP + ' SKIP)')

  # -------------------------------------------------------------------------
  # Scenario 2: MSI downgrade blocked
  # -------------------------------------------------------------------------
  $s2 = New-CvScenario 'msi-downgrade-blocked' 'Scenario 2: MSI 0.1.0 -> old 0.0.9-old-test (downgrade must be blocked)'
  $s2.Notes.Add('MSI MajorUpgrade with DowngradeErrorMessage is expected to reject the older MSI and keep 0.1.0 installed.')
  try {
    $baseline = Get-CvState
    Save-CvState -Scenario $s2 -Label 'baseline' -State $baseline
    Add-RhCheck -Checks $s2.Checks -Id 'S2-BASELINE' -Area 'Baseline' -Description 'Baseline is the target MSI 0.1.0 installation' -Status $(if ($baseline.Installed -and ($baseline.Kind -eq 'Msi') -and ($baseline.Version -eq $script:TargetVersion)) { 'PASS' } else { 'FAIL' }) -Detail ('installed=' + $baseline.Installed + ' kind=' + $baseline.Kind + ' version=' + $baseline.Version)
    $downgrade = Install-RhPackage -Package $oldMsiPackage -LogPath (Join-Path $s2.Dir 's2-downgrade-msi.log')
    $s2.Data['DowngradeAttempt'] = $downgrade
    Add-RhCheck -Checks $s2.Checks -Id 'S2-DOWNGRADE-EXIT' -Area 'Downgrade' -Description 'MSI MajorUpgrade blocks the downgrade to the older package' -Status $(if (-not $downgrade.Success) { 'PASS' } else { 'WARN' }) -Detail ('exit=' + $downgrade.ExitCode + ' kind=' + $downgrade.Kind + ' duration=' + $downgrade.DurationSeconds + 's ' + $downgrade.Note)
    $after = Get-CvState
    Save-CvState -Scenario $s2 -Label 'after-downgrade-attempt' -State $after
    $intact = $after.Installed -and ($after.Kind -eq 'Msi') -and ($after.Version -eq $script:TargetVersion)
    Add-RhCheck -Checks $s2.Checks -Id 'S2-CURRENT-INTACT' -Area 'Downgrade' -Description 'Target version remains installed after the blocked downgrade' -Status $(if ($intact) { 'PASS' } else { 'FAIL' }) -Detail ('installed=' + $after.Installed + ' kind=' + $after.Kind + ' version=' + $after.Version + ' expected=' + $script:TargetVersion)
    Add-RhInstalledChecks -Checks $s2.Checks -State $after -Prefix 'S2-AFTER' -ExpectedVersion $script:TargetVersion -ExpectedKind 'Msi'
    $oldEntries = @($after.UninstallEntries | Where-Object { $_.DisplayVersion -eq $script:OldVersion }).Count
    Add-RhCheck -Checks $s2.Checks -Id 'S2-OLD-ENTRY-ABSENT' -Area 'Downgrade' -Description 'No old 0.0.9 uninstall entry was created by the blocked downgrade' -Status $(if ($oldEntries -eq 0) { 'PASS' } else { 'FAIL' }) -Detail ('oldVersionEntries=' + $oldEntries)
    $s2.Data['VersionAfterAttempt'] = $after.Version
    $s2.Data['KindAfterAttempt'] = $after.Kind
  } catch {
    Add-RhCheck -Checks $s2.Checks -Id 'S2-RUN-ERROR' -Area 'Run' -Description 'Scenario 2 completed without an unexpected error' -Status 'FAIL' -Detail ($_.Exception.Message + ' @ ' + $_.ScriptStackTrace)
    $s2.Notes.Add('Scenario 2 stopped with an error: ' + $_.Exception.Message)
  }
  $r2 = Save-CvScenario -Scenario $s2 -Environment $environment -Metadata $scenarioMetadata
  $scenarioResults.Add($r2)
  Write-RhSection ('Scenario 2 result: ' + $r2.Overall + ' (' + $r2.Counts.PASS + ' PASS / ' + $r2.Counts.FAIL + ' FAIL / ' + $r2.Counts.WARN + ' WARN / ' + $r2.Counts.SKIP + ' SKIP)')

  # -------------------------------------------------------------------------
  # Scenario 3: NSIS upgrade (old NSIS -> target NSIS)
  # -------------------------------------------------------------------------
  $s3 = New-CvScenario 'nsis-upgrade' 'Scenario 3: NSIS 0.0.9-old-test -> 0.1.0 overwrite upgrade'
  $s3.Notes.Add('Old NSIS is a TEST-ONLY 0.0.9-old-test package built from commit 76432bb; it is not a release candidate.')
  try {
    $baseline = Get-CvState
    Save-CvState -Scenario $s3 -Label 'baseline' -State $baseline
    $before = Invoke-CvUninstall -Baseline $baseline -Prefix 'S3-PRE' -Scenario $s3 -LogName 's3-pre-uninstall-msi.log'
    $oldState = Invoke-CvInstall -Package $oldNsisPackage -ExpectedVersion $script:OldVersion -ExpectedKind 'Nsis' -Prefix 'S3-OLD' -Scenario $s3 -Baseline $null -LogName ''
    Add-CvOldSourceChecks -Scenario $s3 -State $oldState -Prefix 'S3-OLD'
    if ($oldState) {
      $upState = Invoke-CvInstall -Package $targetNsisPackage -ExpectedVersion $script:TargetVersion -ExpectedKind 'Nsis' -Prefix 'S3-UPGRADE' -Scenario $s3 -Baseline $oldState -LogName ''
      if ($upState) {
        Add-CvFileReplacementChecks -Scenario $s3 -Before $oldState -After $upState -Prefix 'S3-UPGRADE'
        $s3.Data['OldVersion'] = $oldState.Version
        $s3.Data['UpgradedVersion'] = $upState.Version
        $s3.Data['OldHubCommit'] = $oldState.HubHealth.GitCommit
        $s3.Data['UpgradedHubCommit'] = $upState.HubHealth.GitCommit
      }
    }
  } catch {
    Add-RhCheck -Checks $s3.Checks -Id 'S3-RUN-ERROR' -Area 'Run' -Description 'Scenario 3 completed without an unexpected error' -Status 'FAIL' -Detail ($_.Exception.Message + ' @ ' + $_.ScriptStackTrace)
    $s3.Notes.Add('Scenario 3 stopped with an error: ' + $_.Exception.Message)
  }
  $r3 = Save-CvScenario -Scenario $s3 -Environment $environment -Metadata $scenarioMetadata
  $scenarioResults.Add($r3)
  Write-RhSection ('Scenario 3 result: ' + $r3.Overall + ' (' + $r3.Counts.PASS + ' PASS / ' + $r3.Counts.FAIL + ' FAIL / ' + $r3.Counts.WARN + ' WARN / ' + $r3.Counts.SKIP + ' SKIP)')

  # -------------------------------------------------------------------------
  # Scenario 4: NSIS downgrade overwrite + restore target NSIS
  # -------------------------------------------------------------------------
  $s4 = New-CvScenario 'nsis-downgrade' 'Scenario 4: NSIS 0.1.0 -> old 0.0.9-old-test overwrite (no version guard), then restore 0.1.0'
  $s4.Notes.Add('NSIS has no version guard: installing the older package over the target is expected to overwrite the installation; the target NSIS package is then restored.')
  try {
    $baseline = Get-CvState
    Save-CvState -Scenario $s4 -Label 'baseline' -State $baseline
    Add-RhCheck -Checks $s4.Checks -Id 'S4-BASELINE' -Area 'Baseline' -Description 'Baseline is the target NSIS 0.1.0 installation' -Status $(if ($baseline.Installed -and ($baseline.Kind -eq 'Nsis') -and ($baseline.Version -eq $script:TargetVersion)) { 'PASS' } else { 'FAIL' }) -Detail ('installed=' + $baseline.Installed + ' kind=' + $baseline.Kind + ' version=' + $baseline.Version)
    $downState = Invoke-CvInstall -Package $oldNsisPackage -ExpectedVersion $script:OldVersion -ExpectedKind 'Nsis' -Prefix 'S4-DOWNGRADE' -Scenario $s4 -Baseline $baseline -LogName ''
    Add-CvOldSourceChecks -Scenario $s4 -State $downState -Prefix 'S4-DOWNGRADE'
    if ($downState) {
      Add-CvFileReplacementChecks -Scenario $s4 -Before $baseline -After $downState -Prefix 'S4-DOWNGRADE'
      $s4.Data['DowngradedVersion'] = $downState.Version
      $s4.Data['DowngradedHubCommit'] = $downState.HubHealth.GitCommit
      $restoreState = Invoke-CvInstall -Package $targetNsisPackage -ExpectedVersion $script:TargetVersion -ExpectedKind 'Nsis' -Prefix 'S4-RESTORE' -Scenario $s4 -Baseline $downState -LogName ''
      if ($restoreState) {
        Add-CvFileReplacementChecks -Scenario $s4 -Before $downState -After $restoreState -Prefix 'S4-RESTORE'
        $s4.Data['RestoredVersion'] = $restoreState.Version
        $s4.Data['RestoredHubCommit'] = $restoreState.HubHealth.GitCommit
      }
    }
  } catch {
    Add-RhCheck -Checks $s4.Checks -Id 'S4-RUN-ERROR' -Area 'Run' -Description 'Scenario 4 completed without an unexpected error' -Status 'FAIL' -Detail ($_.Exception.Message + ' @ ' + $_.ScriptStackTrace)
    $s4.Notes.Add('Scenario 4 stopped with an error: ' + $_.Exception.Message)
  }
  $r4 = Save-CvScenario -Scenario $s4 -Environment $environment -Metadata $scenarioMetadata
  $scenarioResults.Add($r4)
  Write-RhSection ('Scenario 4 result: ' + $r4.Overall + ' (' + $r4.Counts.PASS + ' PASS / ' + $r4.Counts.FAIL + ' FAIL / ' + $r4.Counts.WARN + ' WARN / ' + $r4.Counts.SKIP + ' SKIP)')
} catch {
  $fatalError = $_.Exception.Message
  Write-RhError ('Cross-version run stopped with an unexpected error: ' + $fatalError)
}

# ---------------------------------------------------------------------------
# Final state: always leave the target NSIS package installed and healthy
# ---------------------------------------------------------------------------
$finalScenario = New-CvScenario 'final-state' 'Final state: target NSIS installed and healthy'
try {
  $finalScenario = Invoke-CvFinalState -TargetNsisPackage $targetNsisPackage -TargetVersion $script:TargetVersion -Environment $environment
  $r5 = Save-CvScenario -Scenario $finalScenario -Environment $environment -Metadata $scenarioMetadata
  $scenarioResults.Add($r5)
  Write-RhSection ('Final state result: ' + $r5.Overall + ' (' + $r5.Counts.PASS + ' PASS / ' + $r5.Counts.FAIL + ' FAIL / ' + $r5.Counts.WARN + ' WARN / ' + $r5.Counts.SKIP + ' SKIP)')
} catch {
  Add-RhCheck -Checks $finalScenario.Checks -Id 'FINAL-RUN-ERROR' -Area 'Run' -Description 'Final state verification completed without an unexpected error' -Status 'FAIL' -Detail ($_.Exception.Message + ' @ ' + $_.ScriptStackTrace)
  $finalScenario.Notes.Add('Final state verification stopped with an error: ' + $_.Exception.Message)
  $r5 = Save-CvScenario -Scenario $finalScenario -Environment $environment -Metadata $scenarioMetadata
  $scenarioResults.Add($r5)
  Write-RhError ('Final state verification failed: ' + $_.Exception.Message)
}

# ---------------------------------------------------------------------------
# Top-level summary
# ---------------------------------------------------------------------------
$topChecks = New-RhCheckList
foreach ($r in $scenarioResults) {
  Add-RhCheck -Checks $topChecks -Id ('SCENARIO-' + ($r.Name.ToUpperInvariant() -replace '[^A-Z0-9]', '-')) -Area 'Scenario' -Description $r.Title -Status $(if ($r.Counts.FAIL -gt 0) { 'FAIL' } else { 'PASS' }) -Detail ('PASS=' + $r.Counts.PASS + ' FAIL=' + $r.Counts.FAIL + ' WARN=' + $r.Counts.WARN + ' SKIP=' + $r.Counts.SKIP + ' dir=' + $r.Dir)
}
if ($finalScenario) {
  Add-RhCheck -Checks $topChecks -Id 'FINAL-STATE' -Area 'Final' -Description 'Final state is the target NSIS installation with service Running and Local Hub healthy' -Status $(if (($finalScenario.Data['FinalState'].Kind -eq 'Nsis') -and ($finalScenario.Data['FinalState'].Version -eq $script:TargetVersion) -and ($finalScenario.Data['FinalState'].ServiceStatus -eq 'Running') -and $finalScenario.Data['FinalState'].HubHealthOk) { 'PASS' } else { 'FAIL' }) -Detail ('kind=' + $finalScenario.Data['FinalState'].Kind + ' version=' + $finalScenario.Data['FinalState'].Version + ' service=' + $finalScenario.Data['FinalState'].ServiceStatus + ' hubOk=' + $finalScenario.Data['FinalState'].HubHealthOk + ' hubVersion=' + $finalScenario.Data['FinalState'].HubVersion)
}
if ($fatalError) {
  Add-RhCheck -Checks $topChecks -Id 'RUN-FATAL-ERROR' -Area 'Run' -Description 'Cross-version run completed without an unexpected fatal error' -Status 'FAIL' -Detail $fatalError
}

$topNotes = @(
  'Old 0.0.9-old-test packages are test fixtures built from commit 76432bb in build/agents/round3-deploy/old-src; they are NOT release candidates and are kept outside artifacts/win.',
  'MSI uses MajorUpgrade with DowngradeErrorMessage, so installing the older MSI over the newer one is expected to fail (1603/1638) and keep 0.1.0 installed.',
  'NSIS has no version guard: installing the older NSIS package over 0.1.0 is expected to overwrite it; the script then restores the target 0.1.0 NSIS package.',
  'Install/uninstall steps stop and restart RenameHubAgent and briefly interrupt the Local Hub on port 18420; the Go control plane on 18081 and user data directories are not touched.',
  'This evidence is a local development verification artifact; it is not an AcceptanceHub signature or a substitute for independent acceptance. Windows 10 22H2 was not available for this run.'
)
$topData = [ordered]@{
  Packages = $packageMetadata
  Scenarios = @($scenarioResults | ForEach-Object {
      [pscustomobject]@{
        Name = $_.Name
        Title = $_.Title
        Dir = $_.Dir
        Overall = $_.Overall
        Counts = $_.Counts
      }
    })
  FinalState = $(if ($finalScenario) { $finalScenario.Data['FinalState'] } else { $null })
  ControlPlane = $(if ($finalScenario) { $finalScenario.Data['ControlPlane'] } else { $null })
  FatalError = $fatalError
}
$topMetadata = [ordered]@{
  RunDir = $script:RunDir
  TargetVersion = $script:TargetVersion
  OldVersion = $script:OldVersion
  OldPackageLabel = 'old-test (test fixture only, not a release candidate)'
  ScenarioCount = @($scenarioResults).Count
}
Write-RhSummaryMarkdown -Path (Join-Path $script:RunDir 'summary.md') -Title 'RenameHub cross-version upgrade/downgrade verification (DEP-009)' -Environment $environment -Checks $topChecks -Notes $topNotes -Metadata $topMetadata
Save-RhResultJson -Path (Join-Path $script:RunDir 'result.json') -Title 'RenameHub cross-version upgrade/downgrade verification (DEP-009)' -Mode 'CrossVersion' -Environment $environment -Checks $topChecks -Data $topData -Notes $topNotes

$topCounts = Get-RhCheckCounts -Checks $topChecks
$hasFailure = ($topCounts.FAIL -gt 0) -or [bool]$fatalError
Write-RhSection 'Result'
Write-RhInfo ('  Overall : ' + $(if ($hasFailure) { 'FAIL' } else { 'PASS' }) + ' (' + $topCounts.PASS + ' PASS / ' + $topCounts.FAIL + ' FAIL / ' + $topCounts.WARN + ' WARN / ' + $topCounts.SKIP + ' SKIP / ' + $topCounts.INFO + ' INFO)')
Write-RhInfo ('  Evidence: ' + $script:RunDir)
Write-RhInfo ('  Summary : ' + (Join-Path $script:RunDir 'summary.md'))
Write-RhInfo ('  Result  : ' + (Join-Path $script:RunDir 'result.json'))
foreach ($r in $scenarioResults) {
  Write-RhInfo ('  Scenario ' + $r.Name + ': ' + $r.Overall + ' (' + $r.Counts.PASS + ' PASS / ' + $r.Counts.FAIL + ' FAIL / ' + $r.Counts.WARN + ' WARN / ' + $r.Counts.SKIP + ' SKIP) -> ' + $r.Dir)
}
if ($hasFailure) {
  exit 1
}
exit 0
