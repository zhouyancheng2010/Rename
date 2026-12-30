<#
.SYNOPSIS
  Verifies the RenameHub classic Explorer context menu through Shell.Application
  without launching the desktop app.

.DESCRIPTION
  The script is read-only with respect to the RenameHub installation: it never
  writes or removes registry keys, never restarts Explorer and never starts
  RenameHub.exe.

  It performs these steps:
    1. Checks the HKLM registration written by the installers: CLSID,
       InprocServer32 -> RenameHubShellExt.dll, file/folder/drive verb keys and
       AppPath. HKCU leftovers are reported as warnings.
    2. Creates a small test directory under build\shell-verify\<timestamp>\
       (inside the repository) containing a file and a sub-folder.
    3. Uses Shell.Application to enumerate the verbs for a file, a folder and a
       drive, and checks that the RenameHub verb title matches the registered
       MUIVerb.
    4. Invokes the verb through the Shell.Application verb object with
       RENAMEHUB_SHELL_DUMP set to a temporary dump file. The shell extension
       writes the selected paths to that file and returns S_OK before launching
       RenameHub.exe. As a safety net RENAMEHUB_APP_PATH is pointed at
       %SystemRoot%\System32\timeout.exe, so even if the dump variable were not
       inherited, RenameHub.exe (and the browser fallback) would not start.
    5. Compares the dumped paths with the expected file/folder/drive path,
       confirms no new RenameHub.exe process appeared and that Explorer stayed
       alive, then writes result.json, summary.md and raw artifacts to
       artifacts/release/shell-verification/<timestamp>/.

  Multi-select (CTX-002) is not covered by Shell.Application's single-item
  verb API; it must be checked manually in Explorer or by a UI automation test.

  Examples:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-shell-context-menu.ps1
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-shell-context-menu.ps1 -SkipInvoke
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-shell-context-menu.ps1 -KeepTestFiles

.NOTES
  ASCII-only so Windows PowerShell 5.1 reads it consistently on any code page.
  Registration changes belong to packaging\windows\renamehub-service.ps1
  (-Action RegisterContextMenu / UnregisterContextMenu); this script does not
  modify the current installation.
#>
[CmdletBinding()]
param(
  [string]$EvidenceDir = '',
  [string]$TestRoot = '',
  [int]$HubPort = 18420,
  [int]$TimeoutSeconds = 15,
  [switch]$SkipInvoke,
  [switch]$KeepTestFiles,
  [switch]$SkipEventLog
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'install-verify-common.ps1')

function Get-RhVerbMatch {
  param(
    [object]$Item,
    [string]$ExpectedTitle = ''
  )
  $names = @()
  $matched = $null
  foreach ($verb in $Item.Verbs()) {
    $name = [string]$verb.Name
    $names += $name
    if (($null -eq $matched) -and ($name -match 'RenameHub')) {
      $matched = $verb
    }
  }
  $matchedName = ''
  if ($matched) {
    $matchedName = [string]$matched.Name
  }
  return [pscustomobject]@{
    Names = $names
    Matched = $matched
    MatchedName = $matchedName
  }
}

function Invoke-RhShellVerbDump {
  param(
    [object]$Item,
    [object]$MatchedVerb = $null,
    [string]$DumpPath,
    [string]$DebugPath,
    [string]$SentinelAppPath,
    [int]$TimeoutSeconds = 15
  )
  if (Test-Path -LiteralPath $DumpPath) {
    Remove-Item -LiteralPath $DumpPath -Force -ErrorAction SilentlyContinue
  }
  $matched = $MatchedVerb
  $matchedName = ''
  if ($matched) {
    $matchedName = [string]$matched.Name
  } else {
    $match = Get-RhVerbMatch -Item $Item
    $matched = $match.Matched
    $matchedName = $match.MatchedName
  }
  if (-not $matched) {
    return [pscustomobject]@{
      Invoked = $false
      DumpExists = $false
      Paths = @()
      Raw = ''
      MatchedName = ''
      Error = 'RenameHub verb was not found in the enumerated verbs'
    }
  }
  $previousDump = [Environment]::GetEnvironmentVariable('RENAMEHUB_SHELL_DUMP')
  $previousDebug = [Environment]::GetEnvironmentVariable('RENAMEHUB_SHELL_DEBUG')
  $previousApp = [Environment]::GetEnvironmentVariable('RENAMEHUB_APP_PATH')
  try {
    $env:RENAMEHUB_SHELL_DUMP = $DumpPath
    if ($DebugPath) {
      $env:RENAMEHUB_SHELL_DEBUG = $DebugPath
    }
    if ($SentinelAppPath) {
      $env:RENAMEHUB_APP_PATH = $SentinelAppPath
    }
    $matched.DoIt()
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((-not (Test-Path -LiteralPath $DumpPath -PathType Leaf)) -and ((Get-Date) -lt $deadline)) {
      Start-Sleep -Milliseconds 150
    }
  } finally {
    if ($null -eq $previousDump) { Remove-Item Env:RENAMEHUB_SHELL_DUMP -ErrorAction SilentlyContinue } else { $env:RENAMEHUB_SHELL_DUMP = $previousDump }
    if ($null -eq $previousDebug) { Remove-Item Env:RENAMEHUB_SHELL_DEBUG -ErrorAction SilentlyContinue } else { $env:RENAMEHUB_SHELL_DEBUG = $previousDebug }
    if ($null -eq $previousApp) { Remove-Item Env:RENAMEHUB_APP_PATH -ErrorAction SilentlyContinue } else { $env:RENAMEHUB_APP_PATH = $previousApp }
  }
  if (-not (Test-Path -LiteralPath $DumpPath -PathType Leaf)) {
    return [pscustomobject]@{
      Invoked = $true
      DumpExists = $false
      Paths = @()
      Raw = ''
      MatchedName = $matchedName
      Error = 'RENAMEHUB_SHELL_DUMP file was not written within the timeout'
    }
  }
  $raw = [IO.File]::ReadAllText($DumpPath, [Text.Encoding]::UTF8)
  $paths = @()
  $parseError = ''
  try {
    $parsed = $raw | ConvertFrom-Json
    foreach ($entry in @($parsed)) {
      if ($null -ne $entry) {
        $paths += [string]$entry
      }
    }
  } catch {
    $parseError = $_.Exception.Message
  }
  return [pscustomobject]@{
    Invoked = $true
    DumpExists = $true
    Paths = $paths
    Raw = $raw
    MatchedName = $matchedName
    Error = $parseError
  }
}

function Test-RhPathListEquals {
  param(
    [string[]]$Actual,
    [string]$Expected
  )
  if (@($Actual).Count -ne 1) {
    return $false
  }
  $normalize = {
    param([string]$Value)
    $trimmed = $Value.Trim()
    if ($trimmed.Length -gt 3) {
      $trimmed = $trimmed.TrimEnd('\')
    } elseif ($trimmed.Length -eq 3 -and $trimmed.EndsWith(':\')) {
      $trimmed = $trimmed.TrimEnd('\')
    }
    return $trimmed
  }
  $actualNormalized = & $normalize ([string]$Actual[0])
  $expectedNormalized = & $normalize $Expected
  return ($actualNormalized -ieq $expectedNormalized)
}

$repoRoot = Get-RhRepoRoot
$repoPrefix = $repoRoot.TrimEnd('\') + '\'
$environment = Get-RhEnvironmentInfo
$checks = New-RhCheckList
$notes = New-Object System.Collections.Generic.List[string]
$data = [ordered]@{}
$startedAt = Get-Date
$evidence = Resolve-RhEvidenceDirectory -RootName 'shell-verification' -Requested $EvidenceDir
$exitCode = 0
$hasFailure = $false
$testRootResolved = ''
$testRootCreated = $false
$sentinelAppPath = Join-Path $env:SystemRoot 'System32\timeout.exe'
$renamehubBefore = @()
$explorerBefore = @()
$shell = $null

Write-RhSection 'RenameHub Explorer context menu verification (Shell.Application + RENAMEHUB_SHELL_DUMP)'
Write-RhInfo ('  Machine: ' + $environment.ComputerName + ' / ' + $environment.OsCaption + ' ' + $environment.OsVersion + ' (build ' + $environment.OsBuild + ')')
Write-RhInfo ('  PowerShell: ' + $environment.PowerShellVersion + ' admin=' + $environment.IsAdministrator)
Write-RhInfo ('  Repo: ' + $environment.RepoRoot + ' VERSION=' + $environment.RepoVersion + ' git=' + $environment.GitCommit + ' dirty=' + $environment.GitDirtyFiles)
Write-RhInfo ('  Evidence: ' + $evidence)

try {
  # -------------------------------------------------------------------------
  # Registration checks (read-only)
  # -------------------------------------------------------------------------
  $state = Get-RhInstallState -HubPort $HubPort -SkipIsolatedHub -SkipEventLog
  $null = Save-RhStateEvidence -Directory $evidence -Label 'current' -State $state
  $installDir = $state.InstallDir
  $installPrefix = $installDir.TrimEnd('\') + '\'
  $appExe = Join-Path $installDir 'RenameHub.exe'
  $shellDll = Join-Path $installDir 'RenameHubShellExt.dll'
  $expectedTitle = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey 'Software\Classes\*\shell\RenameHub' -Name 'MUIVerb')
  if (-not $expectedTitle) {
    $expectedTitle = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey 'Software\Classes\Directory\shell\RenameHub' -Name 'MUIVerb')
  }
  $data['ExpectedVerbTitle'] = $expectedTitle
  $data['InstallDir'] = $installDir

  Add-RhCheck -Checks $checks -Id 'REG-INSTALLED' -Area 'Registration' -Description 'RenameHub is installed and registered' -Status $(if ($state.Installed) { 'PASS' } else { 'FAIL' }) -Detail ('installDir=' + $installDir + ' kind=' + $state.Kind)
  $clsidOk = ($state.ContextMenu.ClsidHklm -eq 'RenameHub Shell Extension') -and ($state.ContextMenu.InprocServer32 -eq $shellDll) -and ($state.ContextMenu.ThreadingModel -eq 'Apartment') -and (Test-Path -LiteralPath $shellDll -PathType Leaf)
  Add-RhCheck -Checks $checks -Id 'REG-CLSID' -Area 'Registration' -Description 'HKLM CLSID/InprocServer32 point to the installed RenameHubShellExt.dll' -Status $(if ($clsidOk) { 'PASS' } else { 'FAIL' }) -Detail ('CLSID=' + $state.ContextMenu.ClsidHklm + ' DLL=' + $state.ContextMenu.InprocServer32 + ' ThreadingModel=' + $state.ContextMenu.ThreadingModel + ' exists=' + (Test-Path -LiteralPath $shellDll -PathType Leaf))
  $dllUnderInstall = $state.ContextMenu.InprocServer32.StartsWith($installPrefix, [System.StringComparison]::OrdinalIgnoreCase)
  Add-RhCheck -Checks $checks -Id 'REG-DLL-LOCATION' -Area 'Registration' -Description 'Registered shell extension DLL lives in the install directory' -Status $(if ($dllUnderInstall) { 'PASS' } else { 'FAIL' }) -Detail ('dll=' + $state.ContextMenu.InprocServer32)

  $verbsOk = $true
  $titlesConsistent = $true
  $verbDetail = @()
  foreach ($verb in $state.ContextMenu.Verbs) {
    $title = [string]$verb.HklmMuiverb
    if (-not $title) {
      $title = [string]$verb.HklmTitle
    }
    $handlerOk = ($verb.HklmHandler -eq $script:RhShellClsid)
    if (-not ($verb.HklmPresent -and $handlerOk -and $title)) {
      $verbsOk = $false
    }
    if ($expectedTitle -and ($title -ne $expectedTitle)) {
      $titlesConsistent = $false
    }
    $verbDetail += ($verb.Key + ' present=' + $verb.HklmPresent + ' title=' + $title + ' handler=' + $verb.HklmHandler)
  }
  Add-RhCheck -Checks $checks -Id 'REG-VERBS-HKLM' -Area 'Registration' -Description 'HKLM file/folder/drive verbs exist and use the shell extension handler' -Status $(if ($verbsOk) { 'PASS' } else { 'FAIL' }) -Detail ($verbDetail -join '; ')
  Add-RhCheck -Checks $checks -Id 'REG-VERB-TITLE' -Area 'Registration' -Description 'File/folder/drive verb titles are consistent and non-empty' -Status $(if ($titlesConsistent -and $expectedTitle) { 'PASS' } else { 'FAIL' }) -Detail ('expectedTitle=' + $expectedTitle)
  $hkcuPresent = $state.ContextMenu.HkcuClsidPresent -or (@($state.ContextMenu.Verbs | Where-Object { $_.HkcuPresent }).Count -gt 0)
  Add-RhCheck -Checks $checks -Id 'REG-HKCU-LEFTOVER' -Area 'Registration' -Description 'No per-user (HKCU) context menu registration overrides the machine registration' -Status $(if (-not $hkcuPresent) { 'PASS' } else { 'WARN' }) -Detail ('HKCU CLSID present=' + $state.ContextMenu.HkcuClsidPresent)
  $appPathOk = ($state.AppPathHklm -eq $appExe) -and ($state.AppPathHkcu -eq $appExe) -and (Test-Path -LiteralPath $appExe -PathType Leaf)
  Add-RhCheck -Checks $checks -Id 'REG-APPPATH' -Area 'Registration' -Description 'AppPath (HKLM and HKCU) points to the installed RenameHub.exe' -Status $(if ($appPathOk) { 'PASS' } else { 'FAIL' }) -Detail ('HKLM=' + $state.AppPathHklm + ' HKCU=' + $state.AppPathHkcu)

  # -------------------------------------------------------------------------
  # Test data
  # -------------------------------------------------------------------------
  if ($TestRoot) {
    $candidate = $TestRoot
    if (-not [IO.Path]::IsPathRooted($candidate)) {
      $candidate = Join-Path $repoRoot $candidate
    }
    $testRootResolved = [IO.Path]::GetFullPath($candidate)
  } else {
    $testRootResolved = Join-Path (Join-Path (Join-Path $repoRoot 'build') 'shell-verify') (Get-RhTimestamp)
  }
  if (-not $testRootResolved.StartsWith($repoPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw ('TestRoot must stay inside the repository: ' + $testRootResolved)
  }
  if (Test-Path -LiteralPath $testRootResolved) {
    $resolvedExisting = (Resolve-Path -LiteralPath $testRootResolved).Path
    if (-not $resolvedExisting.StartsWith($repoPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
      throw ('Refusing to remove a test directory outside the repository: ' + $resolvedExisting)
    }
    Remove-Item -LiteralPath $resolvedExisting -Recurse -Force
  }
  New-Item -ItemType Directory -Force -Path (Join-Path $testRootResolved 'sample folder') | Out-Null
  [IO.File]::WriteAllText((Join-Path $testRootResolved 'sample.txt'), 'RenameHub context menu verification sample.' + "`r`n", [Text.Encoding]::ASCII)
  [IO.File]::WriteAllText((Join-Path $testRootResolved 'sample folder\inner.txt'), 'inner' + "`r`n", [Text.Encoding]::ASCII)
  $testRootCreated = $true
  $sampleFile = Join-Path $testRootResolved 'sample.txt'
  $sampleFolder = Join-Path $testRootResolved 'sample folder'
  $driveRoot = $env:SystemDrive + '\'
  Add-RhCheck -Checks $checks -Id 'TEST-DATA' -Area 'Setup' -Description 'Temporary test file, folder and drive target are prepared under the repository' -Status 'PASS' -Detail ('file=' + $sampleFile + ' folder=' + $sampleFolder + ' drive=' + $driveRoot + ' testRoot=' + $testRootResolved)
  $data['TestRoot'] = $testRootResolved
  $data['Targets'] = [pscustomobject]@{ File = $sampleFile; Folder = $sampleFolder; Drive = $driveRoot }

  # -------------------------------------------------------------------------
  # Shell.Application enumeration and invocation
  # -------------------------------------------------------------------------
  $renamehubBefore = @(Get-Process -Name 'RenameHub' -ErrorAction SilentlyContinue | ForEach-Object { $_.Id })
  $explorerBefore = @(Get-Process -Name 'explorer' -ErrorAction SilentlyContinue | ForEach-Object { $_.Id })
  $data['RenameHubPidsBefore'] = $renamehubBefore
  $data['ExplorerPidsBefore'] = $explorerBefore

  $shell = New-Object -ComObject Shell.Application
  $folder = $shell.NameSpace($testRootResolved)
  if ($null -eq $folder) {
    throw ('Shell.Application could not open the test directory: ' + $testRootResolved)
  }
  $fileItem = $folder.ParseName('sample.txt')
  $folderItem = $folder.ParseName('sample folder')
  $driveFolder = $shell.NameSpace($driveRoot)
  $driveItem = $null
  if ($driveFolder) {
    $driveItem = $driveFolder.Self
  }
  if ($null -eq $fileItem -or $null -eq $folderItem -or $null -eq $driveItem) {
    throw 'Shell.Application could not resolve the file/folder/drive items for verb enumeration.'
  }

  $targets = @(
    @{ Label = 'file'; Item = $fileItem; Expected = $sampleFile; DumpName = 'dump-file.json' },
    @{ Label = 'folder'; Item = $folderItem; Expected = $sampleFolder; DumpName = 'dump-folder.json' },
    @{ Label = 'drive'; Item = $driveItem; Expected = $driveRoot; DumpName = 'dump-drive.json' }
  )
  $matchedVerbs = @{}

  foreach ($target in $targets) {
    $label = $target.Label
    $match = Get-RhVerbMatch -Item $target.Item
    $matchedVerbs[$label] = $match.Matched
    $verbText = ($match.Names -join "`r`n")
    Save-RhTextFile -Path (Join-Path $evidence ('verbs-' + $label + '.txt')) -Content ($verbText + "`r`n")
    $found = ($null -ne $match.Matched)
    Add-RhCheck -Checks $checks -Id ('ENUM-' + $label.ToUpperInvariant()) -Area 'Enumeration' -Description ('Shell.Application enumerates the RenameHub verb for a ' + $label) -Status $(if ($found) { 'PASS' } else { 'FAIL' }) -Detail ('matched=' + $match.MatchedName + ' totalVerbs=' + $match.Names.Count + ' expectedTitle=' + $expectedTitle)
    if ($found) {
      $titleStatus = 'PASS'
      if ($match.MatchedName -ne $expectedTitle) {
        $titleStatus = 'WARN'
      }
      Add-RhCheck -Checks $checks -Id ('TITLE-' + $label.ToUpperInvariant()) -Area 'Enumeration' -Description ('Enumerated verb title matches the registered MUIVerb for a ' + $label) -Status $titleStatus -Detail ('enumerated=' + $match.MatchedName + ' registered=' + $expectedTitle)
    }
  }

  if ($SkipInvoke) {
    Add-RhCheck -Checks $checks -Id 'INVOKE' -Area 'Invocation' -Description 'Verb invocation writes the selected path to RENAMEHUB_SHELL_DUMP' -Status 'SKIP' -Detail '-SkipInvoke was set'
    $notes.Add('-SkipInvoke was set: only registration and verb enumeration were verified; the dump invocation was not exercised.')
  } else {
    if (-not (Test-Path -LiteralPath $sentinelAppPath -PathType Leaf)) {
      throw ('Safety sentinel executable was not found: ' + $sentinelAppPath)
    }
    $debugPath = Join-Path $evidence 'shell-debug.log'
    foreach ($target in $targets) {
      $label = $target.Label
      $dumpPath = Join-Path $testRootResolved $target.DumpName
      $result = Invoke-RhShellVerbDump -Item $target.Item -MatchedVerb $matchedVerbs[$label] -DumpPath $dumpPath -DebugPath $debugPath -SentinelAppPath $sentinelAppPath -TimeoutSeconds $TimeoutSeconds
      $dumpEvidencePath = Join-Path $evidence $target.DumpName
      if ($result.DumpExists) {
        Copy-Item -LiteralPath $dumpPath -Destination $dumpEvidencePath -Force
      }
      $matchedOk = $false
      if ($result.DumpExists -and -not $result.Error) {
        $matchedOk = Test-RhPathListEquals -Actual $result.Paths -Expected $target.Expected
      }
      $detail = 'matchedVerb=' + $result.MatchedName + ' dumpExists=' + $result.DumpExists + ' paths=' + (@($result.Paths) -join ',') + ' expected=' + $target.Expected
      if ($result.Error) {
        $detail = $detail + ' error=' + $result.Error
      }
      Add-RhCheck -Checks $checks -Id ('INVOKE-' + $label.ToUpperInvariant()) -Area 'Invocation' -Description ('Invoking the verb for a ' + $label + ' dumps exactly the selected path') -Status $(if ($matchedOk) { 'PASS' } else { 'FAIL' }) -Detail $detail
    }
  }

  # -------------------------------------------------------------------------
  # Safety checks: desktop not launched, Explorer stable
  # -------------------------------------------------------------------------
  $renamehubAfter = @(Get-Process -Name 'RenameHub' -ErrorAction SilentlyContinue | ForEach-Object { $_.Id })
  $explorerAfter = @(Get-Process -Name 'explorer' -ErrorAction SilentlyContinue | ForEach-Object { $_.Id })
  $data['RenameHubPidsAfter'] = $renamehubAfter
  $data['ExplorerPidsAfter'] = $explorerAfter
  $newRenameHub = @($renamehubAfter | Where-Object { $renamehubBefore -notcontains $_ })
  Add-RhCheck -Checks $checks -Id 'NO-DESKTOP-LAUNCH' -Area 'Safety' -Description 'The verification did not launch RenameHub.exe' -Status $(if ($newRenameHub.Count -eq 0) { 'PASS' } else { 'FAIL' }) -Detail ('before=' + ($renamehubBefore -join ',') + ' after=' + ($renamehubAfter -join ',') + ' new=' + ($newRenameHub -join ','))

  $explorerChanged = $false
  foreach ($processId in $explorerBefore) {
    if ($explorerAfter -notcontains $processId) {
      $explorerChanged = $true
    }
  }
  $crashEvents = @()
  if (-not $SkipEventLog) {
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
      $crashEvents = @(Get-WinEvent -FilterHashtable @{ LogName = 'Application'; ProviderName = @('Application Error', 'Windows Error Reporting'); StartTime = $startedAt } -ErrorAction SilentlyContinue |
        Where-Object { $_.Message -match 'RenameHub|explorer\.exe' } | Select-Object -First 20)
    } catch {
      $crashEvents = @()
    } finally {
      $ErrorActionPreference = $previous
    }
  }
  $crashLines = @()
  foreach ($event in $crashEvents) {
    $crashLines += ('[' + $event.TimeCreated.ToString('o') + '] ' + $event.ProviderName + ' id=' + $event.Id + ' ' + ($event.Message -replace "`r?`n", ' | '))
  }
  Save-RhTextFile -Path (Join-Path $evidence 'explorer-crash-events.txt') -Content $(if ($crashLines.Count -gt 0) { $crashLines -join "`n" } else { '(none)' })
  $explorerStatus = 'PASS'
  $explorerDetail = 'before=' + ($explorerBefore -join ',') + ' after=' + ($explorerAfter -join ',') + ' crashEvents=' + $crashEvents.Count
  if ($crashEvents.Count -gt 0) {
    $explorerStatus = 'FAIL'
  } elseif ($explorerChanged) {
    $explorerStatus = 'WARN'
    $explorerDetail = $explorerDetail + ' (Explorer PIDs changed during the test; no crash event was recorded)'
  }
  Add-RhCheck -Checks $checks -Id 'EXPLORER-STABLE' -Area 'Safety' -Description 'Explorer stayed alive and no Application Error/WER event mentions RenameHub or explorer.exe' -Status $explorerStatus -Detail $explorerDetail

  Add-RhCheck -Checks $checks -Id 'MULTI-SELECT' -Area 'Coverage' -Description 'Multi-select verb invocation (CTX-002)' -Status 'INFO' -Detail 'Shell.Application single-item verb API does not cover multi-selection; verify manually in Explorer or with a UI automation test.'
  $notes.Add('Shell.Application runs the shell extension in the PowerShell process, so RENAMEHUB_SHELL_DUMP is inherited. Verb invocation uses the Shell.Application verb object (DoIt); FolderItem.InvokeVerb dispatches through the shell host in local testing and did not inherit the dump variable, so the script does not use it.')
  $notes.Add('RENAMEHUB_APP_PATH is temporarily pointed at %SystemRoot%\System32\timeout.exe as a safety net; with RENAMEHUB_SHELL_DUMP set, the extension returns S_OK before resolving or launching the app path.')
  $notes.Add('No registry key, service or installation file was modified. Registration changes are performed by packaging\windows\renamehub-service.ps1.')
  $notes.Add('Multi-select (CTX-002), real Explorer right-click UI rendering and Windows 10 22H2 were not covered by this script; Windows 10 22H2 remains untested.')
} catch {
  $message = $_.Exception.Message
  Write-RhError $message
  Add-RhCheck -Checks $checks -Id 'RUN-ERROR' -Area 'Run' -Description 'Verification run completed without an unexpected error' -Status 'FAIL' -Detail ($message + ' @ ' + $_.ScriptStackTrace)
  $notes.Add('The run stopped with an error: ' + $message)
} finally {
  if ($shell) {
    try {
      [void][Runtime.InteropServices.Marshal]::ReleaseComObject($shell)
    } catch {
    }
    $shell = $null
  }
  [GC]::Collect()
  [GC]::WaitForPendingFinalizers()
  if ($testRootCreated -and -not $KeepTestFiles) {
    try {
      if (Test-Path -LiteralPath $testRootResolved) {
        $resolvedCleanup = (Resolve-Path -LiteralPath $testRootResolved).Path
        if ($resolvedCleanup.StartsWith($repoPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
          Remove-Item -LiteralPath $resolvedCleanup -Recurse -Force
        }
      }
    } catch {
      Write-RhWarn ('Could not remove test directory: ' + $_.Exception.Message)
    }
  } elseif ($testRootCreated -and $KeepTestFiles) {
    Write-RhInfo ('  Test files kept at: ' + $testRootResolved)
  }
  $counts = Get-RhCheckCounts -Checks $checks
  if ($counts.FAIL -gt 0) {
    $hasFailure = $true
  }
  $notesList = @($notes)
  if ($KeepTestFiles) {
    $notesList += 'Test files were kept at ' + $testRootResolved + ' (-KeepTestFiles).'
  } else {
    $notesList += 'Temporary test files under build\shell-verify were removed after the run; the dump JSON files were copied into the evidence directory.'
  }
  $notesList += 'This evidence is a local development verification artifact; it is not an AcceptanceHub signature or a substitute for independent acceptance.'
  $summaryPath = Join-Path $evidence 'summary.md'
  $resultPath = Join-Path $evidence 'result.json'
  $metadata = [ordered]@{
    Mode = 'ShellContextMenu'
    TestRoot = $testRootResolved
    SkipInvoke = [bool]$SkipInvoke
    HubPort = $HubPort
    ExpectedVerbTitle = $data['ExpectedVerbTitle']
  }
  Write-RhSummaryMarkdown -Path $summaryPath -Title 'RenameHub Explorer context menu verification' -Environment $environment -Checks $checks -Notes $notesList -Metadata $metadata
  Save-RhResultJson -Path $resultPath -Title 'RenameHub Explorer context menu verification' -Mode 'ShellContextMenu' -Environment $environment -Checks $checks -Data $data -Notes $notesList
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

if ($hasFailure) {
  exit 1
}
exit $exitCode
