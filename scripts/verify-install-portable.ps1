#requires -Version 5.1
<#
.SYNOPSIS
  Portable / ZIP delivery verification for RenameHub (PKG-004 / PKG-005).

.DESCRIPTION
  Verifies the single-file portable (RenameHub-<version>-portable.exe /EXTRACT)
  and the ZIP portable (RenameHub-<version>-win-x64-portable.zip) on the current
  machine WITHOUT installing or registering anything:

    1. Snapshot the installed app / service / uninstall entries / context menu /
       AppPath / user data / Local Hub on 18420 / control plane on 18081.
    2. Single-file portable: run "portable.exe /EXTRACT", locate the extracted
       directory under %LOCALAPPDATA%\RenameHub\Portable\, verify the file
       layout and version, launch the extracted RenameHub.exe on an ISOLATED
       Local Hub port (default 18432) with an isolated user-data profile,
       verify the SPA renders (tool rail, desktop bridge, native picker bridge),
       the bundled Local Hub health and the page HTML, and take a screenshot.
    3. ZIP portable: expand the ZIP into the evidence folder, verify layout and
       version, launch RenameHub.exe the same way, verify and screenshot.
    4. After each launch: verify the installed app, RenameHubAgent service,
       uninstall entries, context menu, AppPath, install directory, user data
       and the existing Local Hub on 18420 / control plane on 18081 are
       unchanged; verify the portable app's data stayed in the isolated profile.
    5. Clean up the extracted portable directory, ZIP extraction and profiles
       (unless -KeepExtracted), and write result.json + summary.md + raw logs.

  Portable builds never register a service or the context menu by themselves.
  This script never calls renamehub-service.ps1 -Action Register*, never stops
  the installed service and never touches 18081. The existing Local Hub on
  18420 is only read (health check).

  Safe by default: without -DryRun it still only extracts to temporary folders,
  launches the portable app on an isolated port and cleans up. It does not
  install, uninstall or modify the current installation.

.PARAMETER PortablePath
  Single-file portable installer (default: artifacts/win/RenameHub-<VERSION>-portable.exe).

.PARAMETER ZipPath
  ZIP portable archive (default: artifacts/win/RenameHub-<VERSION>-win-x64-portable.zip).

.PARAMETER LaunchPort
  Isolated Local Hub port used by the launched portable app (default: 18432).
  Must not be 18420 or 18081.

.PARAMETER TimeoutSeconds
  Timeout for the launch checks (default: 180).

.PARAMETER EvidenceDir
  Evidence directory (default: artifacts/release/portable-verification/<timestamp>).

.PARAMETER DryRun
  Print the current state and the plan only; extract/launch/cleanup nothing.

.PARAMETER SkipSingle / -SkipZip
  Skip one of the two portable forms.

.PARAMETER KeepExtracted
  Keep the extracted directories and profiles for manual inspection.

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-portable.ps1

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-install-portable.ps1 -DryRun

.NOTES
  ASCII-only so Windows PowerShell 5.1 reads it consistently on any code page.
  Requires Node.js with apps/desktop/node_modules/playwright-core (used for the
  packaged Electron UI smoke test). This is local development evidence, not an
  AcceptanceHub verification.
#>
[CmdletBinding()]
param(
  [string]$PortablePath = '',
  [string]$ZipPath = '',
  [int]$LaunchPort = 18432,
  [int]$TimeoutSeconds = 180,
  [string]$EvidenceDir = '',
  [switch]$DryRun,
  [switch]$SkipSingle,
  [switch]$SkipZip,
  [switch]$KeepExtracted
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'install-verify-common.ps1')

$repoRoot = Get-RhRepoRoot
$version = (Get-Content -LiteralPath (Join-Path $repoRoot 'VERSION') -Raw -Encoding UTF8).Trim()
if (-not $PortablePath) { $PortablePath = Join-Path $repoRoot ('artifacts\win\RenameHub-' + $version + '-portable.exe') }
if (-not $ZipPath) { $ZipPath = Join-Path $repoRoot ('artifacts\win\RenameHub-' + $version + '-win-x64-portable.zip') }
if (-not [IO.Path]::IsPathRooted($PortablePath)) { $PortablePath = Join-Path $repoRoot $PortablePath }
if (-not [IO.Path]::IsPathRooted($ZipPath)) { $ZipPath = Join-Path $repoRoot $ZipPath }
if ($LaunchPort -eq 18420 -or $LaunchPort -eq 18081) {
  Write-RhError ('-LaunchPort must not be 18420 or 18081; got ' + $LaunchPort)
  exit 2
}

$environment = Get-RhEnvironmentInfo -HubPort 18420
$checks = New-RhCheckList
$notes = New-Object System.Collections.Generic.List[string]
$data = [ordered]@{}
$exitCode = 0

$expectedFiles = @(
  'RenameHub.exe',
  'rh-service.exe',
  'RenameHubShellExt.dll',
  'README.txt',
  'scripts\renamehub-service.ps1',
  'resources\app\package.json',
  'resources\app\src\main.js',
  'resources\app\src\preload.js',
  'resources\hub\rh-hub.exe',
  'resources\hub\web\index.html'
)

function Get-QuickHealth {
  param([int]$Port)
  try {
    $r = Invoke-RestMethod -Uri ('http://127.0.0.1:' + $Port + '/api/v1/health') -TimeoutSec 3 -ErrorAction Stop
    return [pscustomobject]@{ Ok = ($r.ok -eq $true); Version = [string]$r.data.version; Commit = [string]$r.data.git_commit; Raw = $r }
  } catch {
    return [pscustomobject]@{ Ok = $false; Version = ''; Commit = ''; Raw = $null }
  }
}

function Get-DirFileCount {
  param([string]$Path)
  if (-not (Test-Path -LiteralPath $Path -PathType Container)) { return 0 }
  try { return @(Get-ChildItem -LiteralPath $Path -Recurse -File -ErrorAction SilentlyContinue).Count } catch { return -1 }
}

function Get-PortableDirList {
  $root = Join-Path $env:LOCALAPPDATA 'RenameHub\Portable'
  if (-not (Test-Path -LiteralPath $root -PathType Container)) { return @() }
  return @(Get-ChildItem -LiteralPath $root -Directory -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
}

function Get-Snapshot {
  param([string]$Label)
  $state = Get-RhInstallState -HubPort 18420 -SkipIsolatedHub -SkipEventLog
  $svcList = @(Get-Service -Name 'RenameHub*' -ErrorAction SilentlyContinue | ForEach-Object { [ordered]@{ Name = $_.Name; Status = [string]$_.Status } })
  $svcQc = ''
  try {
    $qc = & sc.exe qc RenameHubAgent 2>&1
    $svcQc = (@($qc) -join "`n")
  } catch { $svcQc = '' }
  $appData = Join-Path $env:APPDATA 'RenameHub'
  $localData = Join-Path $env:LOCALAPPDATA 'RenameHub\data'
  $snap = [ordered]@{
    label = $Label
    captured_at = (Get-Date).ToString('yyyy-MM-ddTHH:mm:ssK')
    installed = [bool]$state.Installed
    install_kind = [string]$state.Kind
    install_dir = [string]$state.InstallDir
    install_dir_file_count = $(if ($state.InstallDir) { Get-DirFileCount -Path $state.InstallDir } else { 0 })
    service_exists = [bool]$state.Service.Exists
    service_status = [string]$state.Service.Status
    service_image_path = [string]$state.Service.ImagePath
    service_registry_start = [string]$state.Service.RegistryStart
    service_registry_delayed = [string]$state.Service.RegistryDelayedAutostart
    services = $svcList
    service_qc = $svcQc
    uninstall_entries = @($state.UninstallEntries | ForEach-Object { [ordered]@{ key = [string]$_.KeyName; version = [string]$_.DisplayVersion } })
    uninstall_entry_count = @($state.UninstallEntries).Count
    context_clsid = [string]$state.ContextMenu.ClsidHklm
    context_dll = [string]$state.ContextMenu.InprocServer32
    context_hkcu_clsid = [bool]$state.ContextMenu.HkcuClsidPresent
    apppath_hklm = [string]$state.AppPathHklm
    apppath_hkcu = [string]$state.AppPathHkcu
    appdata_file_count = Get-DirFileCount -Path $appData
    localdata_file_count = Get-DirFileCount -Path $localData
    portable_dirs = @(Get-PortableDirList)
    hub_18420 = (Get-QuickHealth -Port 18420)
    control_plane_18081 = (Get-QuickHealth -Port 18081)
  }
  return $snap
}

function Save-SnapshotFile {
  param([string]$Directory, [string]$Label, [object]$Snapshot)
  $path = Join-Path $Directory ($Label + '-state.json')
  Save-RhJsonFile -Path $path -Value $Snapshot
  return $path
}

function Compare-PortableSideEffects {
  param(
    [System.Collections.ArrayList]$Checks,
    [object]$Before,
    [object]$After,
    [string]$Prefix
  )
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-SERVICE-UNCHANGED') -Area 'NoRegistration' -Description 'Portable run does not change the RenameHubAgent service' -Status $(if (($Before.service_exists -eq $After.service_exists) -and ($Before.service_image_path -eq $After.service_image_path) -and ($Before.service_status -eq $After.service_status) -and (@($After.services).Count -eq @($Before.services).Count)) { 'PASS' } else { 'FAIL' }) -Detail ('before=' + $Before.service_exists + '/' + $Before.service_status + '/' + $Before.service_image_path + ' after=' + $After.service_exists + '/' + $After.service_status + '/' + $After.service_image_path + ' services=' + @($After.services).Count)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-UNINSTALL-UNCHANGED') -Area 'NoRegistration' -Description 'Portable run does not add or change uninstall entries' -Status $(if (($Before.uninstall_entry_count -eq $After.uninstall_entry_count) -and (($Before.uninstall_entries | ConvertTo-Json -Compress) -eq ($After.uninstall_entries | ConvertTo-Json -Compress))) { 'PASS' } else { 'FAIL' }) -Detail ('before=' + $Before.uninstall_entry_count + ' after=' + $After.uninstall_entry_count)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-CONTEXT-UNCHANGED') -Area 'NoRegistration' -Description 'Portable run does not change the context-menu registration' -Status $(if (($Before.context_clsid -eq $After.context_clsid) -and ($Before.context_dll -eq $After.context_dll) -and ($Before.context_hkcu_clsid -eq $After.context_hkcu_clsid)) { 'PASS' } else { 'FAIL' }) -Detail ('before=' + $Before.context_clsid + ' / ' + $Before.context_dll + ' after=' + $After.context_clsid + ' / ' + $After.context_dll)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-APPPATH-UNCHANGED') -Area 'NoRegistration' -Description 'Portable run does not change AppPath' -Status $(if (($Before.apppath_hklm -eq $After.apppath_hklm) -and ($Before.apppath_hkcu -eq $After.apppath_hkcu)) { 'PASS' } else { 'FAIL' }) -Detail ('before=' + $Before.apppath_hklm + ' after=' + $After.apppath_hklm)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-INSTALLDIR-UNCHANGED') -Area 'NoRegistration' -Description 'Portable run does not change the installed program directory' -Status $(if (($Before.install_dir -eq $After.install_dir) -and ($Before.install_dir_file_count -eq $After.install_dir_file_count)) { 'PASS' } else { 'FAIL' }) -Detail ('before=' + $Before.install_dir + ' files=' + $Before.install_dir_file_count + ' after files=' + $After.install_dir_file_count)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-APPDATA-UNCHANGED') -Area 'NoRegistration' -Description 'Portable run does not write into %APPDATA%\RenameHub' -Status $(if ($Before.appdata_file_count -eq $After.appdata_file_count) { 'PASS' } else { 'WARN' }) -Detail ('before_files=' + $Before.appdata_file_count + ' after_files=' + $After.appdata_file_count)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-HUB-18420-UNAFFECTED') -Area 'Isolation' -Description 'Existing installed Local Hub on 18420 stays healthy' -Status $(if ($After.hub_18420.Ok -and ($After.hub_18420.Version -eq $version)) { 'PASS' } else { 'FAIL' }) -Detail ('ok=' + $After.hub_18420.Ok + ' version=' + $After.hub_18420.Version + ' commit=' + $After.hub_18420.Commit)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-CONTROL-PLANE-18081-UNAFFECTED') -Area 'Isolation' -Description 'Go control plane on 18081 stays healthy' -Status $(if ($After.control_plane_18081.Ok) { 'PASS' } else { 'WARN' }) -Detail ('ok=' + $After.control_plane_18081.Ok + ' version=' + $After.control_plane_18081.Version)
}

function Invoke-PortableLaunch {
  param(
    [string]$Exe,
    [string]$AppRoot,
    [string]$Label,
    [string]$EvidenceDir,
    [int]$Port,
    [int]$TimeoutSeconds
  )
  $profileDir = Join-Path $EvidenceDir ('profile-' + $Label)
  if (Test-Path -LiteralPath $profileDir) { Remove-Item -LiteralPath $profileDir -Recurse -Force }
  New-Item -ItemType Directory -Force -Path $profileDir | Out-Null
  $screenshot = Join-Path $EvidenceDir ('portable-' + $Label + '.png')
  $outJson = Join-Path $EvidenceDir ('launch-' + $Label + '.json')
  $logPath = Join-Path $EvidenceDir ('launch-' + $Label + '.log')
  $nodeExe = (Get-Command 'node.exe' -ErrorAction SilentlyContinue).Source
  if (-not $nodeExe) { throw 'node.exe was not found on PATH.' }
  $desktopDir = Join-Path $repoRoot 'apps\desktop'
  $launchScript = Join-Path $repoRoot 'build\portable-verify\launch-check.mjs'
  $nodeArgs = @($launchScript, $Exe, [string]$Port, $profileDir, $screenshot, $outJson, $desktopDir)
  $psi = New-Object System.Diagnostics.ProcessStartInfo
  $psi.FileName = $nodeExe
  $psi.Arguments = (($nodeArgs | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }) -join ' ')
  $psi.UseShellExecute = $false
  $psi.RedirectStandardOutput = $true
  $psi.RedirectStandardError = $true
  $psi.CreateNoWindow = $true
  $proc = New-Object System.Diagnostics.Process
  $proc.StartInfo = $psi
  $null = $proc.Start()
  $stdout = $proc.StandardOutput.ReadToEndAsync()
  $stderr = $proc.StandardError.ReadToEndAsync()
  $finished = $proc.WaitForExit($TimeoutSeconds * 1000)
  if (-not $finished) {
    try { $proc.Kill() } catch { }
    Save-RhTextFile -Path $logPath -Content ('launch-check timeout after ' + $TimeoutSeconds + 's')
    return [pscustomobject]@{ ExitCode = -1; Result = $null; ProfileDir = $profileDir; Screenshot = $screenshot; OutJson = $outJson; LogPath = $logPath; Timeout = $true }
  }
  $logText = ('exit=' + $proc.ExitCode + "`n--- stdout ---`n" + $stdout.Result + "`n--- stderr ---`n" + $stderr.Result + "`n")
  Save-RhTextFile -Path $logPath -Content $logText
  $res = $null
  if (Test-Path -LiteralPath $outJson -PathType Leaf) {
    try { $res = Get-Content -LiteralPath $outJson -Raw -Encoding UTF8 | ConvertFrom-Json } catch { $res = $null }
  }
  # Playwright closes the Electron main process, but Windows can leave
  # renderer/utility child processes (same exe name) briefly alive, which keeps
  # the extracted RenameHub.exe locked. Stop the whole tree rooted at the
  # recorded app_pid (only our launched app; never the installed app).
  if ($res -and $res.app_pid) {
    try { Stop-LaunchTree -RootPid ([int]$res.app_pid) } catch { }
    Start-Sleep -Milliseconds 1500
  }
  return [pscustomobject]@{ ExitCode = [int]$proc.ExitCode; Result = $res; ProfileDir = $profileDir; Screenshot = $screenshot; OutJson = $outJson; LogPath = $logPath; Timeout = $false }
}

function Stop-LaunchTree {
  param([int]$RootPid)
  if ($RootPid -le 0) { return }
  $all = @(Get-CimInstance Win32_Process -ErrorAction SilentlyContinue)
  $targets = New-Object 'System.Collections.Generic.HashSet[int]'
  [void]$targets.Add($RootPid)
  $changed = $true
  while ($changed) {
    $changed = $false
    foreach ($p in $all) {
      if ($targets.Contains([int]$p.ParentProcessId) -and -not $targets.Contains([int]$p.ProcessId)) {
        [void]$targets.Add([int]$p.ProcessId)
        $changed = $true
      }
    }
  }
  foreach ($targetPid in @($targets)) {
    try { Stop-Process -Id $targetPid -Force -ErrorAction SilentlyContinue } catch { }
  }
}

function Add-LaunchChecks {
  param(
    [System.Collections.ArrayList]$Checks,
    [object]$Launch,
    [string]$Label,
    [string]$AppRoot,
    [string]$ExpectedVersion,
    [int]$Port
  )
  $r = $Launch.Result
  $okLaunch = ($Launch.ExitCode -eq 0) -and ($null -ne $r) -and ($r.page_loaded -eq $true)
  Add-RhCheck -Checks $Checks -Id ($Label + '-LAUNCH') -Area 'Launch' -Description 'Portable RenameHub.exe launches and renders the SPA on an isolated port' -Status $(if ($okLaunch) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $Launch.ExitCode + ' page_loaded=' + $(if ($r) { $r.page_loaded } else { 'no-result' }) + ' timeout=' + $Launch.Timeout + ' error=' + $(if ($r) { $r.error } else { '' }))
  if ($r) {
    Add-RhCheck -Checks $Checks -Id ($Label + '-PAGE') -Area 'Launch' -Description 'SPA shell, brand, desktop bridge and native picker bridge are present' -Status $(if ($r.selectors.tool_rail -and $r.desktop_bridge -and $r.picker_bridge) { 'PASS' } else { 'FAIL' }) -Detail ('tool_rail=' + $r.selectors.tool_rail + ' brand=' + $r.selectors.brand + ' desktop_bridge=' + $r.desktop_bridge + ' picker_bridge=' + $r.picker_bridge + ' title=' + $r.page_title)
    Add-RhCheck -Checks $Checks -Id ($Label + '-HUB-ISOLATED') -Area 'Hub' -Description 'Bundled Local Hub starts on the isolated port and reports the expected version' -Status $(if ($r.hub_health -and $r.hub_health.ok -and ([string]$r.hub_health.data.version -eq $ExpectedVersion)) { 'PASS' } else { 'FAIL' }) -Detail ('port=' + $Port + ' health=' + $(if ($r.hub_health) { ($r.hub_health | ConvertTo-Json -Compress -Depth 5) } else { 'none' }))
    Add-RhCheck -Checks $Checks -Id ($Label + '-PAGE-HTML') -Area 'Hub' -Description 'Bundled Local Hub serves the SPA HTML' -Status $(if (($r.hub_html_status -eq 200) -and $r.hub_html_has_app) { 'PASS' } else { 'FAIL' }) -Detail ('status=' + $r.hub_html_status + ' has_app=' + $r.hub_html_has_app)
    Add-RhCheck -Checks $Checks -Id ($Label + '-PAGE-ERRORS') -Area 'Launch' -Description 'Renderer reported no page errors or console errors' -Status $(if ((@($r.page_errors).Count -eq 0) -and (@($r.console_errors).Count -eq 0)) { 'PASS' } else { 'WARN' }) -Detail ('page_errors=' + @($r.page_errors).Count + ' console_errors=' + @($r.console_errors).Count + ' ' + ((@($r.page_errors) + @($r.console_errors)) -join ' | '))
    Add-RhCheck -Checks $Checks -Id ($Label + '-SCREENSHOT') -Area 'Launch' -Description 'Screenshot captured' -Status $(if (Test-Path -LiteralPath $Launch.Screenshot -PathType Leaf) { 'PASS' } else { 'FAIL' }) -Detail ('path=' + $Launch.Screenshot)
    Add-RhCheck -Checks $Checks -Id ($Label + '-HUB-STOPPED') -Area 'Launch' -Description 'Bundled Local Hub stops after the app exits' -Status $(if ($r.hub_stopped_after_exit -eq $true) { 'PASS' } else { 'FAIL' }) -Detail ('hub_stopped_after_exit=' + $r.hub_stopped_after_exit)
    Add-RhCheck -Checks $Checks -Id ($Label + '-PROFILE-DATA') -Area 'Isolation' -Description 'Portable app data is written to the isolated profile (not the installed data directory)' -Status $(if (Test-Path -LiteralPath (Join-Path $Launch.ProfileDir 'data') -PathType Container) { 'PASS' } else { 'WARN' }) -Detail ('profile=' + $Launch.ProfileDir + ' profile_data_exists=' + (Test-Path -LiteralPath (Join-Path $Launch.ProfileDir 'data') -PathType Container))
    Add-RhCheck -Checks $Checks -Id ($Label + '-EXISTING-HUB-DURING') -Area 'Isolation' -Description 'Existing 18420 Local Hub stayed healthy while the portable app ran' -Status $(if ($r.existing_hub_18420_ok -and $r.existing_hub_18420_ok_after) { 'PASS' } else { 'FAIL' }) -Detail ('during=' + $r.existing_hub_18420_ok + ' after=' + $r.existing_hub_18420_ok_after)
  }
}

function Remove-PortableDir {
  param([string]$Path, [int]$Retries = 15)
  if (-not $Path -or -not (Test-Path -LiteralPath $Path)) { return $true }
  # Stop only processes whose executable lives under this directory (never the
  # installed app or other agents' builds).
  $prefix = [IO.Path]::GetFullPath($Path).TrimEnd('\') + '\'
  try {
    foreach ($p in @(Get-CimInstance Win32_Process -ErrorAction SilentlyContinue | Where-Object { $_.ExecutablePath -and $_.ExecutablePath.StartsWith($prefix, [System.StringComparison]::OrdinalIgnoreCase) })) {
      try { Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue } catch { }
    }
  } catch { }
  for ($i = 0; $i -lt $Retries; $i++) {
    try { Remove-Item -LiteralPath $Path -Recurse -Force -ErrorAction Stop } catch { }
    if (-not (Test-Path -LiteralPath $Path)) { return $true }
    Start-Sleep -Milliseconds 1500
  }
  return (-not (Test-Path -LiteralPath $Path))
}

function Test-PortableLayout {
  param([System.Collections.ArrayList]$Checks, [string]$Root, [string]$Prefix, [string]$ExpectedVersion)
  $missing = @()
  foreach ($rel in $expectedFiles) {
    if (-not (Test-Path -LiteralPath (Join-Path $Root $rel) -PathType Leaf)) { $missing += $rel }
  }
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-FILES') -Area 'Layout' -Description 'Portable directory contains the required application files' -Status $(if ($missing.Count -eq 0) { 'PASS' } else { 'FAIL' }) -Detail ('root=' + $Root + ' missing=' + ($missing -join ', '))
  $pkgVersion = ''
  $exeVersion = ''
  try {
    $pkg = Get-Content -LiteralPath (Join-Path $Root 'resources\app\package.json') -Raw -Encoding UTF8 | ConvertFrom-Json
    $pkgVersion = [string]$pkg.version
  } catch { }
  try {
    $vi = (Get-Item -LiteralPath (Join-Path $Root 'RenameHub.exe')).VersionInfo
    $exeVersion = [string]$vi.ProductVersion
  } catch { }
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-VERSION') -Area 'Version' -Description 'Portable files report the expected version' -Status $(if (($pkgVersion -eq $ExpectedVersion) -and ($exeVersion -eq $ExpectedVersion)) { 'PASS' } else { 'FAIL' }) -Detail ('expected=' + $ExpectedVersion + ' package.json=' + $pkgVersion + ' RenameHub.exe=' + $exeVersion)
}

if ($DryRun) {
  Write-RhSection 'DRY RUN - portable / ZIP verification (no extraction, launch or cleanup)'
  $snap = Get-Snapshot -Label 'dry-run'
  Write-RhInfo ('  Installed      : ' + $snap.installed + ' kind=' + $snap.install_kind + ' dir=' + $snap.install_dir)
  Write-RhInfo ('  Service        : exists=' + $snap.service_exists + ' status=' + $snap.service_status + ' image=' + $snap.service_image_path)
  Write-RhInfo ('  Uninstall      : count=' + $snap.uninstall_entry_count)
  Write-RhInfo ('  Context menu   : CLSID=' + $snap.context_clsid + ' DLL=' + $snap.context_dll)
  Write-RhInfo ('  Hub 18420      : ok=' + $snap.hub_18420.Ok + ' version=' + $snap.hub_18420.Version)
  Write-RhInfo ('  Control 18081  : ok=' + $snap.control_plane_18081.Ok)
  Write-RhInfo ('  Portable dirs  : ' + (@($snap.portable_dirs) -join ', '))
  Write-RhInfo ('  Single portable: ' + $PortablePath + ' (exists=' + (Test-Path -LiteralPath $PortablePath -PathType Leaf) + ')')
  Write-RhInfo ('  ZIP portable   : ' + $ZipPath + ' (exists=' + (Test-Path -LiteralPath $ZipPath -PathType Leaf) + ')')
  Write-RhInfo ('  Launch port    : ' + $LaunchPort)
  Write-RhInfo '  Plan: extract single-file portable -> launch extracted app -> verify -> compare snapshots -> cleanup; same for ZIP.'
  exit 0
}

$evidence = Resolve-RhEvidenceDirectory -RootName 'portable-verification' -Requested $EvidenceDir
$metadata = [ordered]@{
  Mode = 'PortableZip'
  Version = $version
  SinglePortable = $PortablePath
  ZipPortable = $ZipPath
  LaunchPort = $LaunchPort
  EvidenceDir = $evidence
}

Write-RhSection ('RenameHub portable verification: version=' + $version + ', launchPort=' + $LaunchPort)
Write-RhInfo ('  Evidence: ' + $evidence)

# Node launch helper (kept under build/, git-ignored; not part of evidence)
$nodeScriptDir = Join-Path $repoRoot 'build\portable-verify'
if (-not (Test-Path -LiteralPath $nodeScriptDir -PathType Container)) { New-Item -ItemType Directory -Force -Path $nodeScriptDir | Out-Null }
$nodeScript = @'
import { createRequire } from "node:module";
import { writeFileSync } from "node:fs";
import path from "node:path";

const [exe, portArg, profileDir, screenshot, outJson, desktopDir] = process.argv.slice(2);
const port = Number(portArg);
const require = createRequire(path.join(desktopDir, "package.json"));
const { _electron: electron } = require("playwright-core");
const hubUrl = `http://127.0.0.1:${port}`;
const existingUrl = "http://127.0.0.1:18420";

async function health(url) {
  try {
    const r = await fetch(`${url}/api/v1/health`, { signal: AbortSignal.timeout(1500) });
    if (!r.ok) return null;
    return await r.json();
  } catch {
    return null;
  }
}
function delay(ms) { return new Promise((resolve) => setTimeout(resolve, ms)); }

const result = {
  exe,
  port,
  app_pid: null,
  app_pid_terminated_by_script: false,
  launched: false,
  page_loaded: false,
  selectors: { tool_rail: false, brand: false },
  desktop_bridge: false,
  picker_bridge: false,
  page_title: "",
  hub_health: null,
  hub_html_status: null,
  hub_html_has_app: false,
  page_errors: [],
  console_errors: [],
  screenshot: "",
  existing_hub_18420_ok: false,
  existing_hub_18420_ok_after: false,
  hub_stopped_after_exit: false,
  error: "",
};

const env = { ...process.env, RENAMEHUB_E2E: "1", RENAMEHUB_USER_DATA: profileDir, RENAMEHUB_HUB_PORT: String(port) };
for (const key of ["ELECTRON_RUN_AS_NODE", "RENAMEHUB_URL", "RENAMEHUB_HUB_EXE", "RENAMEHUB_WEB_ROOT", "RENAMEHUB_DATA_DIR"]) delete env[key];

let app;
try {
  app = await electron.launch({ executablePath: exe, env, timeout: 60000 });
  try { result.app_pid = app.process()?.pid ?? null; } catch {}
  result.launched = true;
  const page = await app.firstWindow({ timeout: 30000 });
  page.on("pageerror", (error) => result.page_errors.push(String(error && error.message ? error.message : error)));
  page.on("console", (message) => { if (message.type() === "error") result.console_errors.push(message.text()); });
  await page.locator(".tool-rail").waitFor({ timeout: 30000 });
  result.selectors.tool_rail = true;
  result.selectors.brand = await page.locator(".brand-full, .brand-short").first().isVisible().catch(() => false);
  result.page_title = await page.title();
  result.desktop_bridge = await page.evaluate(() => window.renamehubDesktop?.isDesktop === true);
  result.picker_bridge = await page.evaluate(
    () => typeof window.renamehubDesktop?.pickFiles === "function" && typeof window.renamehubDesktop?.pickFolders === "function",
  );
  await page.screenshot({ path: screenshot, fullPage: false });
  result.screenshot = screenshot;
  result.hub_health = await health(hubUrl);
  try {
    const r = await fetch(`${hubUrl}/`, { signal: AbortSignal.timeout(3000) });
    result.hub_html_status = r.status;
    const text = await r.text();
    result.hub_html_has_app = /id=["']app["']/.test(text) && /RenameHub/i.test(text);
  } catch {}
  result.page_loaded = true;
  result.existing_hub_18420_ok = !!(await health(existingUrl));
} catch (error) {
  result.error = String(error && error.message ? error.message : error);
} finally {
  if (app) await Promise.race([app.close().catch(() => {}), delay(15000)]);
}
if (result.app_pid) {
  for (let i = 0; i < 20; i++) {
    try { process.kill(result.app_pid, 0); } catch { break; }
    await delay(300);
  }
  try {
    process.kill(result.app_pid);
    result.app_pid_terminated_by_script = true;
    await delay(1000);
  } catch {}
}
const deadline = Date.now() + 15000;
while (Date.now() < deadline) {
  if (!(await health(hubUrl))) break;
  await delay(300);
}
result.hub_stopped_after_exit = !(await health(hubUrl));
result.existing_hub_18420_ok_after = !!(await health(existingUrl));
writeFileSync(outJson, JSON.stringify(result, null, 2));
if (!result.page_loaded || result.page_errors.length > 0 || !result.desktop_bridge || !result.hub_health || !result.hub_health.ok) process.exit(1);
process.exit(0);
'@
Save-RhTextFile -Path (Join-Path $nodeScriptDir 'launch-check.mjs') -Content $nodeScript

$data['Before'] = $null
$data['Single'] = $null
$data['Zip'] = $null
$singleExtractDir = ''
$zipExtractDir = ''
$singleLaunch = $null
$zipLaunch = $null
$hasFailure = $false

try {
  $before = Get-Snapshot -Label 'before'
  $null = Save-SnapshotFile -Directory $evidence -Label 'before' -Snapshot $before
  $data['Before'] = $before
  Write-RhSection 'Before'
  Write-RhInfo ('  Installed      : ' + $before.installed + ' kind=' + $before.install_kind + ' dir=' + $before.install_dir + ' files=' + $before.install_dir_file_count)
  Write-RhInfo ('  Service        : exists=' + $before.service_exists + ' status=' + $before.service_status + ' image=' + $before.service_image_path)
  Write-RhInfo ('  Uninstall      : count=' + $before.uninstall_entry_count)
  Write-RhInfo ('  Hub 18420      : ok=' + $before.hub_18420.Ok + ' version=' + $before.hub_18420.Version)
  Write-RhInfo ('  Control 18081  : ok=' + $before.control_plane_18081.Ok)
  Add-RhCheck -Checks $checks -Id 'PRE-18420' -Area 'Isolation' -Description 'Existing installed Local Hub on 18420 is healthy before the test' -Status $(if ($before.hub_18420.Ok) { 'PASS' } else { 'FAIL' }) -Detail ('ok=' + $before.hub_18420.Ok + ' version=' + $before.hub_18420.Version + ' commit=' + $before.hub_18420.Commit)

  # ---------------- Single-file portable ----------------
  if (-not $SkipSingle) {
    Write-RhSection 'Single-file portable: /EXTRACT'
    $singleExists = Test-Path -LiteralPath $PortablePath -PathType Leaf
    Add-RhCheck -Checks $checks -Id 'SINGLE-PACKAGE' -Area 'Package' -Description 'Single-file portable exists' -Status $(if ($singleExists) { 'PASS' } else { 'FAIL' }) -Detail ('path=' + $PortablePath)
    if ($singleExists) {
      $beforeDirs = @(Get-PortableDirList)
      $beforeDirsJson = ($beforeDirs | ConvertTo-Json -Compress)
      $extractLog = Join-Path $evidence 'single-extract.log'
      $started = Get-Date
      $p = Start-Process -FilePath $PortablePath -ArgumentList '/EXTRACT' -PassThru -Wait
      $extractCode = [int]$p.ExitCode
      $duration = [math]::Round(((Get-Date) - $started).TotalSeconds, 1)
      Save-RhTextFile -Path $extractLog -Content ('command="' + $PortablePath + '" /EXTRACT' + "`nexit=" + $extractCode + "`nduration_s=" + $duration + "`n")
      $afterDirs = @(Get-PortableDirList)
      $newDirs = @($afterDirs | Where-Object { $beforeDirs -notcontains $_ })
      $singleExtractDir = ''
      if ($newDirs.Count -gt 0) {
        $singleExtractDir = Join-Path (Join-Path $env:LOCALAPPDATA 'RenameHub\Portable') $newDirs[0]
      } elseif ($afterDirs.Count -gt 0) {
        # /EXTRACT skips extraction when the target directory already exists.
        # Pick the newest complete portable directory (the old 0.1.0-e918cd2
        # directory from an earlier build is not the current 0.1.0-2b278be one).
        $cands = @()
        foreach ($dn in $afterDirs) {
          $full = Join-Path (Join-Path $env:LOCALAPPDATA 'RenameHub\Portable') $dn
          if ((Test-Path -LiteralPath (Join-Path $full 'RenameHub.exe') -PathType Leaf) -and
              (Test-Path -LiteralPath (Join-Path $full 'rh-service.exe') -PathType Leaf) -and
              (Test-Path -LiteralPath (Join-Path $full 'resources\hub\rh-hub.exe') -PathType Leaf)) {
            $cands += Get-Item -LiteralPath $full
          }
        }
        if ($cands.Count -gt 0) {
          $singleExtractDir = ($cands | Sort-Object LastWriteTime -Descending | Select-Object -First 1).FullName
        }
      }
      $data['Single'] = [ordered]@{ package = $PortablePath; extract_exit = $extractCode; extract_duration_s = $duration; before_dirs = $beforeDirs; after_dirs = $afterDirs; new_dirs = $newDirs; extract_dir = $singleExtractDir; extract_log = $extractLog }
      $extractComplete = ($singleExtractDir -and (Test-Path -LiteralPath (Join-Path $singleExtractDir 'RenameHub.exe') -PathType Leaf))
      # portable.nsi ends with Quit, and NSIS Quit in a section returns exit code 2
      # (confirmed with a minimal NSIS Quit test). /EXTRACT still extracts all
      # files and does not launch the app; accept 0, or 2 when extraction is
      # complete, and record the exact code.
      $extractOk = ($extractCode -eq 0) -or (($extractCode -eq 2) -and $extractComplete)
      $extractNote = if ($extractCode -eq 2) { '; exit 2 is the NSIS Quit return code of portable.nsi (verified with a minimal NSIS test); extraction completed and the app was not launched' } else { '' }
      Add-RhCheck -Checks $checks -Id 'SINGLE-EXTRACT-EXIT' -Area 'Extract' -Description 'Single-file portable /EXTRACT completes (exit 0, or NSIS Quit exit 2 with a complete extraction)' -Status $(if ($extractOk) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $extractCode + ' duration=' + $duration + 's extraction_complete=' + $extractComplete + $extractNote)
      Add-RhCheck -Checks $checks -Id 'SINGLE-EXTRACT-DIR' -Area 'Extract' -Description 'Extraction directory created under %LOCALAPPDATA%\RenameHub\Portable' -Status $(if ($singleExtractDir -and (Test-Path -LiteralPath $singleExtractDir -PathType Container)) { 'PASS' } else { 'FAIL' }) -Detail ('dir=' + $singleExtractDir + ' new=' + ($newDirs -join ',') + ' before=' + ($beforeDirs -join ',') + ' after=' + ($afterDirs -join ','))
      if ($singleExtractDir -and (Test-Path -LiteralPath $singleExtractDir -PathType Container)) {
        Test-PortableLayout -Checks $checks -Root $singleExtractDir -Prefix 'SINGLE' -ExpectedVersion $version
        Write-RhSection 'Single-file portable: launch on isolated port'
        $singleLaunch = Invoke-PortableLaunch -Exe (Join-Path $singleExtractDir 'RenameHub.exe') -AppRoot $singleExtractDir -Label 'single' -EvidenceDir $evidence -Port $LaunchPort -TimeoutSeconds $TimeoutSeconds
        Add-LaunchChecks -Checks $checks -Launch $singleLaunch -Label 'SINGLE' -AppRoot $singleExtractDir -ExpectedVersion $version -Port $LaunchPort
        $data['Single']['launch'] = $singleLaunch
        $after = Get-Snapshot -Label 'after-single'
        $null = Save-SnapshotFile -Directory $evidence -Label 'after-single' -Snapshot $after
        $data['AfterSingle'] = $after
        Compare-PortableSideEffects -Checks $checks -Before $before -After $after -Prefix 'SINGLE'
      }
    }
  } else {
    Add-RhCheck -Checks $checks -Id 'SINGLE' -Area 'Package' -Description 'Single-file portable verified' -Status 'SKIP' -Detail '-SkipSingle'
  }

  # ---------------- ZIP portable ----------------
  if (-not $SkipZip) {
    Write-RhSection 'ZIP portable: expand and launch on isolated port'
    $zipExists = Test-Path -LiteralPath $ZipPath -PathType Leaf
    Add-RhCheck -Checks $checks -Id 'ZIP-PACKAGE' -Area 'Package' -Description 'ZIP portable exists' -Status $(if ($zipExists) { 'PASS' } else { 'FAIL' }) -Detail ('path=' + $ZipPath)
    if ($zipExists) {
      $zipExtractDir = Join-Path $evidence 'zip-extract'
      if (Test-Path -LiteralPath $zipExtractDir) { Remove-Item -LiteralPath $zipExtractDir -Recurse -Force }
      New-Item -ItemType Directory -Force -Path $zipExtractDir | Out-Null
      $started = Get-Date
      $zipOk = $true
      $zipError = ''
      $zipTool = ''
      try {
        $tarExe = (Get-Command 'tar.exe' -ErrorAction SilentlyContinue).Source
        if ($tarExe) {
          $zipTool = 'tar.exe -xf'
          $tarProc = Start-Process -FilePath $tarExe -ArgumentList ('-xf "' + $ZipPath + '" -C "' + $zipExtractDir + '"') -PassThru -Wait -WindowStyle Hidden
          if ($tarProc.ExitCode -ne 0) { $zipOk = $false; $zipError = 'tar.exe exit ' + $tarProc.ExitCode }
        } else {
          $zipTool = 'Expand-Archive'
          Expand-Archive -LiteralPath $ZipPath -DestinationPath $zipExtractDir -Force
        }
      } catch {
        $zipOk = $false
        $zipError = $_.Exception.Message
      }
      $duration = [math]::Round(((Get-Date) - $started).TotalSeconds, 1)
      Add-RhCheck -Checks $checks -Id 'ZIP-EXTRACT' -Area 'Extract' -Description 'ZIP portable expands successfully' -Status $(if ($zipOk) { 'PASS' } else { 'FAIL' }) -Detail ('tool=' + $zipTool + ' duration=' + $duration + 's error=' + $zipError)
      if ($zipOk) {
        Test-PortableLayout -Checks $checks -Root $zipExtractDir -Prefix 'ZIP' -ExpectedVersion $version
        $zipLaunch = Invoke-PortableLaunch -Exe (Join-Path $zipExtractDir 'RenameHub.exe') -AppRoot $zipExtractDir -Label 'zip' -EvidenceDir $evidence -Port $LaunchPort -TimeoutSeconds $TimeoutSeconds
        Add-LaunchChecks -Checks $checks -Launch $zipLaunch -Label 'ZIP' -AppRoot $zipExtractDir -ExpectedVersion $version -Port $LaunchPort
        $data['Zip'] = [ordered]@{ package = $ZipPath; extract_dir = $zipExtractDir; extract_duration_s = $duration; launch = $zipLaunch }
        $afterZip = Get-Snapshot -Label 'after-zip'
        $null = Save-SnapshotFile -Directory $evidence -Label 'after-zip' -Snapshot $afterZip
        $data['AfterZip'] = $afterZip
        Compare-PortableSideEffects -Checks $checks -Before $before -After $afterZip -Prefix 'ZIP'
      }
    }
  } else {
    Add-RhCheck -Checks $checks -Id 'ZIP' -Area 'Package' -Description 'ZIP portable verified' -Status 'SKIP' -Detail '-SkipZip'
  }
} catch {
  $message = $_.Exception.Message
  Write-RhError $message
  Add-RhCheck -Checks $checks -Id 'RUN-ERROR' -Area 'Run' -Description 'Verification run completed without an unexpected error' -Status 'FAIL' -Detail ($message + ' @ ' + $_.ScriptStackTrace)
  $notes.Add('The run stopped with an error: ' + $message)
} finally {
  # Cleanup (always attempt; the installed app is never touched)
  Write-RhSection 'Cleanup'
  $cleanup = [ordered]@{ single_extract_dir = $singleExtractDir; single_removed = $false; zip_extract_dir = $zipExtractDir; zip_removed = $false; profiles_removed = $false }
  try {
    foreach ($ln in @($singleLaunch, $zipLaunch)) {
      if ($ln -and $ln.Result -and $ln.Result.app_pid) {
        try { Stop-LaunchTree -RootPid ([int]$ln.Result.app_pid) } catch { }
      }
    }
    Start-Sleep -Milliseconds 500
    if ($singleExtractDir -and (Test-Path -LiteralPath $singleExtractDir -PathType Container)) {
      if ($KeepExtracted) {
        Write-RhInfo ('  Keeping single-file extraction (-KeepExtracted): ' + $singleExtractDir)
        $cleanup.single_removed = $true
      } else {
        $cleanup.single_removed = Remove-PortableDir -Path $singleExtractDir
        if (-not $cleanup.single_removed) { Write-RhWarn ('Could not remove ' + $singleExtractDir) }
      }
    } else { $cleanup.single_removed = $true }
    if ($zipExtractDir -and (Test-Path -LiteralPath $zipExtractDir -PathType Container)) {
      if ($KeepExtracted) {
        Write-RhInfo ('  Keeping ZIP extraction (-KeepExtracted): ' + $zipExtractDir)
        $cleanup.zip_removed = $true
      } else {
        $cleanup.zip_removed = Remove-PortableDir -Path $zipExtractDir
        if (-not $cleanup.zip_removed) { Write-RhWarn ('Could not remove ' + $zipExtractDir) }
      }
    } else { $cleanup.zip_removed = $true }
    if (-not $KeepExtracted) {
      $profilesOk = $true
      foreach ($name in @('profile-single', 'profile-zip')) {
        $pd = Join-Path $evidence $name
        if (Test-Path -LiteralPath $pd -PathType Container) {
          if (-not (Remove-PortableDir -Path $pd -Retries 6)) { $profilesOk = $false; Write-RhWarn ('Could not remove profile ' + $pd) }
        }
      }
      $cleanup.profiles_removed = $profilesOk
    } else { $cleanup.profiles_removed = $true }
  } catch {
    Write-RhWarn ('Cleanup error: ' + $_.Exception.Message)
  }
  $data['Cleanup'] = $cleanup

  if (-not $SkipSingle -and $singleExtractDir) {
    Add-RhCheck -Checks $checks -Id 'SINGLE-CLEANUP' -Area 'Cleanup' -Description 'Extracted single-file portable directory is cleaned up' -Status $(if ($cleanup.single_removed) { 'PASS' } else { 'FAIL' }) -Detail ('dir=' + $singleExtractDir + ' removed=' + $cleanup.single_removed + ' keep=' + $KeepExtracted)
  }
  if (-not $SkipZip -and $zipExtractDir) {
    Add-RhCheck -Checks $checks -Id 'ZIP-CLEANUP' -Area 'Cleanup' -Description 'ZIP extraction directory and profiles are cleaned up' -Status $(if ($cleanup.zip_removed -and $cleanup.profiles_removed) { 'PASS' } else { 'FAIL' }) -Detail ('zip_removed=' + $cleanup.zip_removed + ' profiles_removed=' + $cleanup.profiles_removed + ' keep=' + $KeepExtracted)
  }

  $counts = Get-RhCheckCounts -Checks $checks
  if ($counts.FAIL -gt 0) { $hasFailure = $true }
  $notesList = @($notes)
  $notesList += 'Portable builds do not register the RenameHubAgent service or the classic context menu by themselves; the existing installation on 18420 is only read and must stay unchanged.'
  $notesList += 'The portable app is launched on an isolated Local Hub port (default 18432) with an isolated Electron user-data profile; its data stays in that profile and is removed afterwards.'
  $notesList += 'Single-file portable /EXTRACT writes only to %LOCALAPPDATA%\RenameHub\Portable\<version>-<build>; the extraction directory is removed after the test unless -KeepExtracted is given.'
  $notesList += 'This evidence is a local development verification artifact; it is not an AcceptanceHub signature or a substitute for independent acceptance.'
  $summaryPath = Join-Path $evidence 'summary.md'
  $resultPath = Join-Path $evidence 'result.json'
  Write-RhSummaryMarkdown -Path $summaryPath -Title 'RenameHub portable / ZIP verification (PKG-004 / PKG-005)' -Environment $environment -Checks $checks -Notes $notesList -Metadata $metadata
  Save-RhResultJson -Path $resultPath -Title 'RenameHub portable / ZIP verification (PKG-004 / PKG-005)' -Mode 'PortableZip' -Environment $environment -Checks $checks -Data $data -Notes $notesList
  Write-RhSection 'Result'
  Write-RhInfo ('  Overall : ' + $(if ($hasFailure) { 'FAIL' } else { 'PASS' }) + ' (' + $counts.PASS + ' PASS / ' + $counts.FAIL + ' FAIL / ' + $counts.WARN + ' WARN / ' + $counts.SKIP + ' SKIP / ' + $counts.INFO + ' INFO)')
  Write-RhInfo ('  Evidence: ' + $evidence)
  Write-RhInfo ('  Summary : ' + $summaryPath)
  Write-RhInfo ('  Result  : ' + $resultPath)
  foreach ($check in $checks) {
    if ($check.Status -eq 'FAIL') { Write-RhError ('  ' + $check.Id + ': ' + $check.Description + ' - ' + $check.Detail) }
  }
}
if ($hasFailure) { exit 1 }
exit $exitCode
