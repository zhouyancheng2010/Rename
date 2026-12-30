# Shared helpers for RenameHub install / upgrade / uninstall verification.
#
# This file is intentionally ASCII-only so Windows PowerShell 5.1 reads it
# consistently regardless of the system code page. Dot-source it from the
# scripts in this directory:
#
#   . (Join-Path $PSScriptRoot "install-verify-common.ps1")
#
# Design rules:
#   * Read-only by default. Destructive helpers are only called by callers that
#     received an explicit -Execute / -ConfirmDestructive switch.
#   * Never delete or modify anything outside the repository, except the
#     documented installer / uninstaller actions themselves.
#   * Never collect tokens, passwords or cookies into evidence.

$script:RhServiceName = 'RenameHubAgent'
$script:RhShellClsid = '{6F1D2A3B-4C5E-4A7B-9D8C-1E2F3A4B5C6D}'
$script:RhAppKey = 'Software\RenameHub'
$script:RhServiceKey = 'Software\RenameHubAgent'
$script:RhClsidKey = 'Software\Classes\CLSID\' + $script:RhShellClsid
$script:RhVerbKeys = @(
  'Software\Classes\*\shell\RenameHub',
  'Software\Classes\Directory\shell\RenameHub',
  'Software\Classes\Drive\shell\RenameHub'
)
$script:RhProcessNames = @('RenameHub.exe', 'rh-hub.exe', 'rh-service.exe')
$script:RhDefaultHubPort = 18420

function Get-RhRepoRoot {
  return (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
}

function Test-RhAdministrator {
  $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
  $principal = New-Object Security.Principal.WindowsPrincipal($identity)
  return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Write-RhSection {
  param([string]$Message)
  Write-Host ''
  Write-Host ('== ' + $Message + ' ==') -ForegroundColor Cyan
}

function Write-RhInfo {
  param([string]$Message)
  Write-Host $Message
}

function Write-RhWarn {
  param([string]$Message)
  Write-Host ('WARN: ' + $Message) -ForegroundColor Yellow
}

function Write-RhError {
  param([string]$Message)
  Write-Host ('ERROR: ' + $Message) -ForegroundColor Red
}

function Get-RhTimestamp {
  return (Get-Date -Format 'yyyyMMdd-HHmmss')
}

function ConvertTo-RhSafeText {
  param([string]$Text)
  if ($null -eq $Text) {
    return ''
  }
  $value = [string]$Text
  # Redact anything that looks like a credential before it can reach evidence.
  $value = [regex]::Replace(
    $value,
    '(?i)(password|passwd|secret|token|rh-token)\s*[=:]\s*[^\s"'']+',
    '$1=<redacted>'
  )
  return $value
}

function Save-RhTextFile {
  param(
    [string]$Path,
    [string]$Content
  )
  $parent = Split-Path -Parent $Path
  if ($parent -and -not (Test-Path -LiteralPath $parent -PathType Container)) {
    New-Item -ItemType Directory -Force -Path $parent | Out-Null
  }
  $text = ConvertTo-RhSafeText -Text $Content
  [IO.File]::WriteAllText($Path, $text, (New-Object System.Text.UTF8Encoding($false)))
}

function Save-RhJsonFile {
  param(
    [string]$Path,
    [object]$Value
  )
  $json = $Value | ConvertTo-Json -Depth 12
  Save-RhTextFile -Path $Path -Content ($json + "`n")
}

function Resolve-RhEvidenceDirectory {
  param(
    [string]$RootName = 'install-verification',
    [string]$Requested = '',
    [string]$Suffix = ''
  )
  $repoRoot = Get-RhRepoRoot
  $baseRoot = Join-Path (Join-Path (Join-Path $repoRoot 'artifacts') 'release') $RootName
  if ($Requested) {
    if (-not [IO.Path]::IsPathRooted($Requested)) {
      $Requested = Join-Path $repoRoot $Requested
    }
    $full = [IO.Path]::GetFullPath($Requested)
    $repoPrefix = $repoRoot.TrimEnd('\') + '\'
    if (-not $full.StartsWith($repoPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
      throw ('Evidence directory must stay inside the repository: ' + $full)
    }
    if (-not (Test-Path -LiteralPath $full -PathType Container)) {
      New-Item -ItemType Directory -Force -Path $full | Out-Null
    }
    return $full
  }
  if (-not (Test-Path -LiteralPath $baseRoot -PathType Container)) {
    New-Item -ItemType Directory -Force -Path $baseRoot | Out-Null
  }
  $stamp = Get-RhTimestamp
  $leaf = $stamp
  if ($Suffix) {
    $leaf = $leaf + '-' + $Suffix
  }
  $candidate = Join-Path $baseRoot $leaf
  $attempt = 2
  while (Test-Path -LiteralPath $candidate) {
    $candidate = Join-Path $baseRoot ($leaf + '-' + $attempt)
    $attempt++
  }
  New-Item -ItemType Directory -Force -Path $candidate | Out-Null
  return $candidate
}

function Open-RhRegistryBaseKey {
  param([string]$Hive)
  $view = [Microsoft.Win32.RegistryView]::Registry64
  if ($Hive -eq 'HKLM') {
    return [Microsoft.Win32.RegistryKey]::OpenBaseKey([Microsoft.Win32.RegistryHive]::LocalMachine, $view)
  }
  return [Microsoft.Win32.RegistryKey]::OpenBaseKey([Microsoft.Win32.RegistryHive]::CurrentUser, $view)
}

function Test-RhRegistryKey {
  param(
    [string]$Hive,
    [string]$SubKey
  )
  $base = Open-RhRegistryBaseKey -Hive $Hive
  try {
    $key = $base.OpenSubKey($SubKey)
    if ($null -eq $key) {
      return $false
    }
    $key.Close()
    return $true
  } finally {
    $base.Close()
  }
}

function Get-RhRegistryValue {
  param(
    [string]$Hive,
    [string]$SubKey,
    [string]$Name = ''
  )
  $base = Open-RhRegistryBaseKey -Hive $Hive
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
      return $value
    } finally {
      $key.Close()
    }
  } finally {
    $base.Close()
  }
}

function Write-RhRegistryKeyDump {
  param(
    [Microsoft.Win32.RegistryKey]$Key,
    [string]$Path,
    [System.Collections.Generic.List[string]]$Lines
  )
  $Lines.Add('[' + $Path + ']')
  $names = @($Key.GetValueNames() | Sort-Object)
  foreach ($name in $names) {
    $display = '(Default)'
    if ($name) {
      $display = $name
    }
    $kind = ''
    $value = $null
    try {
      $kind = [string]$Key.GetValueKind($name)
      $value = $Key.GetValue($name, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
    } catch {
      $kind = '?'
      $value = ''
    }
    if ($null -eq $value) {
      $text = ''
    } elseif ($value -is [string[]]) {
      $text = ($value -join ';')
    } elseif ($value -is [byte[]]) {
      $text = [BitConverter]::ToString($value)
    } else {
      $text = [string]$value
    }
    $Lines.Add('    ' + $display + '    ' + $kind + '    ' + $text)
  }
  $Lines.Add('')
  $subNames = @($Key.GetSubKeyNames() | Sort-Object)
  foreach ($subName in $subNames) {
    $sub = $Key.OpenSubKey($subName)
    if ($null -eq $sub) {
      continue
    }
    try {
      Write-RhRegistryKeyDump -Key $sub -Path ($Path + '\' + $subName) -Lines $Lines
    } finally {
      $sub.Close()
    }
  }
}

function Get-RhRegistryDumpText {
  param(
    [string]$Hive,
    [string]$SubKey
  )
  $base = Open-RhRegistryBaseKey -Hive $Hive
  try {
    $key = $base.OpenSubKey($SubKey)
    if ($null -eq $key) {
      return ('[not present] ' + $Hive + '\' + $SubKey)
    }
    try {
      $lines = New-Object System.Collections.Generic.List[string]
      Write-RhRegistryKeyDump -Key $key -Path ($Hive + '\' + $SubKey) -Lines $lines
      return ($lines -join "`n")
    } finally {
      $key.Close()
    }
  } finally {
    $base.Close()
  }
}

function Invoke-RhCapture {
  param(
    [string]$FilePath,
    [string[]]$Arguments = @()
  )
  $previous = $ErrorActionPreference
  $ErrorActionPreference = 'Continue'
  try {
    $lines = @()
    $code = -1
    try {
      $lines = & $FilePath @Arguments 2>&1 | ForEach-Object {
        if ($_ -is [System.Management.Automation.ErrorRecord]) {
          $_.ToString()
        } else {
          [string]$_
        }
      }
      $code = $LASTEXITCODE
    } catch {
      $lines = @($_.Exception.Message)
      $code = -1
    }
    $text = (@($lines) -join "`n").TrimEnd()
    return [pscustomobject]@{
      ExitCode = [int]$code
      Output = @($lines)
      Text = $text
    }
  } finally {
    $ErrorActionPreference = $previous
  }
}

function Get-RhEnvironmentInfo {
  param([int]$HubPort = 18420)
  $repoRoot = Get-RhRepoRoot
  $os = $null
  try {
    $os = Get-CimInstance -ClassName Win32_OperatingSystem -ErrorAction Stop
  } catch {
    try {
      $os = Get-WmiObject -Class Win32_OperatingSystem
    } catch {
      $os = $null
    }
  }
  $versionFile = Join-Path $repoRoot 'VERSION'
  $versionText = ''
  if (Test-Path -LiteralPath $versionFile -PathType Leaf) {
    $versionText = ([IO.File]::ReadAllText($versionFile, [Text.Encoding]::UTF8)).Trim()
  }
  $gitCommit = ''
  $gitBranch = ''
  $gitDirty = ''
  $git = Get-Command git.exe -ErrorAction SilentlyContinue
  if ($git) {
    $commit = Invoke-RhCapture -FilePath $git.Source -Arguments @('-C', $repoRoot, 'rev-parse', '--short', 'HEAD')
    if ($commit.ExitCode -eq 0) {
      $gitCommit = $commit.Text.Trim()
    }
    $branch = Invoke-RhCapture -FilePath $git.Source -Arguments @('-C', $repoRoot, 'rev-parse', '--abbrev-ref', 'HEAD')
    if ($branch.ExitCode -eq 0) {
      $gitBranch = $branch.Text.Trim()
    }
    $dirty = Invoke-RhCapture -FilePath $git.Source -Arguments @('-C', $repoRoot, 'status', '--porcelain')
    if ($dirty.ExitCode -eq 0) {
      $lines = @($dirty.Output | Where-Object { $_ -and ([string]$_).Trim().Length -gt 0 })
      $gitDirty = [string]$lines.Count
    }
  }
  $osCaption = ''
  $osVersion = ''
  $osBuild = ''
  if ($os) {
    $osCaption = [string]$os.Caption
    $osVersion = [string]$os.Version
    $osBuild = [string]$os.BuildNumber
  }
  return [pscustomobject]@{
    Timestamp = (Get-Date).ToString('o')
    ComputerName = [string]$env:COMPUTERNAME
    UserName = [string]$env:USERNAME
    IsAdministrator = (Test-RhAdministrator)
    PowerShellVersion = [string]$PSVersionTable.PSVersion
    PowerShellEdition = [string]$PSVersionTable.PSEdition
    OsCaption = $osCaption
    OsVersion = $osVersion
    OsBuild = $osBuild
    RepoRoot = $repoRoot
    RepoVersion = $versionText
    GitCommit = $gitCommit
    GitBranch = $gitBranch
    GitDirtyFiles = $gitDirty
    HubPort = $HubPort
  }
}

function Get-RhPackageInfo {
  param(
    [string]$Path,
    [string]$Kind = 'Auto'
  )
  if (-not $Path) {
    throw 'Package path is required.'
  }
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
    throw ('Package was not found: ' + $Path)
  }
  $resolved = (Resolve-Path -LiteralPath $Path).Path
  $leaf = Split-Path -Leaf $resolved
  $extension = [IO.Path]::GetExtension($resolved).ToLowerInvariant()
  $detectedKind = ''
  if ($extension -eq '.msi') {
    $detectedKind = 'Msi'
  } elseif ($extension -eq '.exe') {
    if ($leaf -match '(?i)(setup|installer).*\.exe$' -and $leaf -notmatch '(?i)portable') {
      $detectedKind = 'Nsis'
    } else {
      throw ('Unsupported executable package (expected a RenameHub installer such as RenameHub-<version>-setup.exe): ' + $leaf)
    }
  } else {
    throw ('Unsupported package type: ' + $leaf)
  }
  if ($Kind -and $Kind -ne 'Auto') {
    if ($Kind -ne $detectedKind) {
      throw ('Package kind mismatch: requested ' + $Kind + ' but ' + $leaf + ' looks like ' + $detectedKind + '.')
    }
  }
  $version = ''
  if ($leaf -match '(?i)RenameHub-(?<ver>\d+(?:\.\d+){1,3})') {
    $version = $Matches['ver']
  }
  $sha256 = (Get-FileHash -LiteralPath $resolved -Algorithm SHA256).Hash.ToLowerInvariant()
  $sumFile = Join-Path (Split-Path -Parent $resolved) 'SHA256SUMS.txt'
  $expected = ''
  if (Test-Path -LiteralPath $sumFile -PathType Leaf) {
    foreach ($line in [IO.File]::ReadAllLines($sumFile, [Text.Encoding]::UTF8)) {
      if ($line -match '^\s*([0-9a-fA-F]{64})\s+\*?(.+?)\s*$') {
        if ($Matches[2].Trim() -eq $leaf) {
          $expected = $Matches[1].ToLowerInvariant()
          break
        }
      }
    }
  }
  return [pscustomobject]@{
    Path = $resolved
    FileName = $leaf
    Kind = $detectedKind
    Version = $version
    SizeBytes = (Get-Item -LiteralPath $resolved).Length
    Sha256 = $sha256
    ChecksumFile = $(if (Test-Path -LiteralPath $sumFile -PathType Leaf) { $sumFile } else { '' })
    ExpectedSha256 = $expected
    ChecksumMatch = $(if ($expected) { $expected -eq $sha256 } else { $null })
  }
}

function Find-RhPreviousPackage {
  param(
    [string]$CurrentVersion,
    [string]$PreferredKind = ''
  )
  if (-not $CurrentVersion) {
    return $null
  }
  try {
    $current = [version]$CurrentVersion
  } catch {
    return $null
  }
  $repoRoot = Get-RhRepoRoot
  $winDir = Join-Path $repoRoot 'artifacts\win'
  if (-not (Test-Path -LiteralPath $winDir -PathType Container)) {
    return $null
  }
  $candidates = @()
  foreach ($file in (Get-ChildItem -LiteralPath $winDir -File -ErrorAction SilentlyContinue)) {
    $name = $file.Name
    if ($name -notmatch '(?i)^RenameHub-(?<ver>\d+(?:\.\d+){1,3})(?<suffix>.*)$') {
      continue
    }
    $candidateVersion = $null
    try {
      $candidateVersion = [version]$Matches['ver']
    } catch {
      continue
    }
    if ($candidateVersion -ge $current) {
      continue
    }
    $suffix = $Matches['suffix']
    $kind = ''
    if ($suffix -match '(?i)\.msi$') {
      $kind = 'Msi'
    } elseif ($suffix -match '(?i)-setup\.exe$') {
      $kind = 'Nsis'
    } else {
      continue
    }
    $candidates += [pscustomobject]@{
      Path = $file.FullName
      Version = $candidateVersion
      Kind = $kind
      Name = $name
    }
  }
  if ($candidates.Count -eq 0) {
    return $null
  }
  $filtered = $candidates
  if ($PreferredKind) {
    $sameKind = @($candidates | Where-Object { $_.Kind -eq $PreferredKind })
    if ($sameKind.Count -gt 0) {
      $filtered = $sameKind
    }
  }
  $best = $filtered | Sort-Object -Property @{ Expression = { $_.Version }; Descending = $true } | Select-Object -First 1
  return $best
}

function Get-RhMsiUninstallEntries {
  $entries = @()
  $roots = @(
    'Software\Microsoft\Windows\CurrentVersion\Uninstall',
    'Software\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall'
  )
  $base = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
    [Microsoft.Win32.RegistryHive]::LocalMachine,
    [Microsoft.Win32.RegistryView]::Registry64
  )
  try {
    foreach ($root in $roots) {
      $rootKey = $base.OpenSubKey($root)
      if ($null -eq $rootKey) {
        continue
      }
      try {
        foreach ($name in $rootKey.GetSubKeyNames()) {
          $sub = $rootKey.OpenSubKey($name)
          if ($null -eq $sub) {
            continue
          }
          try {
            $displayName = [string]$sub.GetValue('DisplayName', '')
            if ($displayName -notlike 'RenameHub*') {
              continue
            }
            $entries += [pscustomobject]@{
              RegistryPath = 'HKLM\' + $root + '\' + $name
              KeyName = $name
              DisplayName = $displayName
              DisplayVersion = [string]$sub.GetValue('DisplayVersion', '')
              InstallLocation = [string]$sub.GetValue('InstallLocation', '')
              UninstallString = [string]$sub.GetValue('UninstallString', '')
              QuietUninstallString = [string]$sub.GetValue('QuietUninstallString', '')
              WindowsInstaller = [int]$sub.GetValue('WindowsInstaller', 0)
            }
          } finally {
            $sub.Close()
          }
        }
      } finally {
        $rootKey.Close()
      }
    }
  } finally {
    $base.Close()
  }
  return $entries
}

function Get-RhHubHealth {
  param([int]$Port = 18420)
  $url = 'http://127.0.0.1:' + $Port + '/api/v1/health'
  $previous = $ErrorActionPreference
  $ErrorActionPreference = 'Continue'
  try {
    # Invoke-RestMethod is used instead of Invoke-WebRequest: on Windows
    # PowerShell 5.1 the latter can take several seconds per localhost call.
    $parsed = Invoke-RestMethod -Uri $url -TimeoutSec 3 -ErrorAction Stop
    $body = ''
    try {
      $body = $parsed | ConvertTo-Json -Depth 6 -Compress
    } catch {
      $body = [string]$parsed
    }
    $ok = $false
    $version = ''
    $gitCommit = ''
    if ($parsed -and $parsed.ok -eq $true) {
      $ok = $true
      if ($parsed.data) {
        $version = [string]$parsed.data.version
        $gitCommit = [string]$parsed.data.git_commit
      }
    }
    return [pscustomobject]@{
      Url = $url
      Reachable = $true
      StatusCode = 200
      Ok = $ok
      Version = $version
      GitCommit = $gitCommit
      Body = $body
      Error = ''
    }
  } catch {
    return [pscustomobject]@{
      Url = $url
      Reachable = $false
      StatusCode = 0
      Ok = $false
      Version = ''
      GitCommit = ''
      Body = ''
      Error = $_.Exception.Message
    }
  } finally {
    $ErrorActionPreference = $previous
  }
}

function Get-RhFreeTcpPort {
  $listener = New-Object System.Net.Sockets.TcpListener([System.Net.IPAddress]::Loopback, 0)
  try {
    $listener.Start()
    $endpoint = $listener.LocalEndpoint
    return [int]$endpoint.Port
  } finally {
    $listener.Stop()
  }
}

function Get-RhPortListener {
  param([int]$Port)
  $listeners = @()
  # netstat is noticeably faster than Get-NetTCPConnection on some hosts.
  $netstat = Invoke-RhCapture -FilePath 'netstat.exe' -Arguments @('-ano')
  foreach ($line in $netstat.Output) {
    if ($line -match '^\s*TCP\s+(\S+):(\d+)\s+\S+\s+LISTENING\s+(\d+)\s*$') {
      if ([int]$Matches[2] -eq $Port) {
        $processId = [int]$Matches[3]
        $processPath = ''
        $processName = ''
        try {
          $process = Get-Process -Id $processId -ErrorAction Stop
          $processName = [string]$process.ProcessName
          $processPath = [string]$process.Path
        } catch {
          $processPath = ''
          $processName = ''
        }
        $listeners += [pscustomobject]@{
          LocalAddress = $Matches[1]
          LocalPort = $Port
          ProcessId = $processId
          ProcessName = $processName
          ExecutablePath = $processPath
        }
      }
    }
  }
  return $listeners
}

function Test-RhHubIsolated {
  param(
    [string]$HubExe,
    [string]$WebRoot,
    [string]$ExpectedVersion = '',
    [int]$TimeoutSeconds = 20
  )
  if (-not $HubExe -or -not (Test-Path -LiteralPath $HubExe -PathType Leaf)) {
    return [pscustomobject]@{
      Executed = $false
      Ok = $false
      Port = 0
      Version = ''
      GitCommit = ''
      Error = 'rh-hub.exe was not found'
      Body = ''
    }
  }
  $port = Get-RhFreeTcpPort
  $repoRoot = Get-RhRepoRoot
  $tempRoot = Join-Path (Join-Path $repoRoot 'build') 'install-verify-temp'
  if (-not (Test-Path -LiteralPath $tempRoot -PathType Container)) {
    New-Item -ItemType Directory -Force -Path $tempRoot | Out-Null
  }
  $dataDir = Join-Path $tempRoot ('hub-data-' + [guid]::NewGuid().ToString('N'))
  New-Item -ItemType Directory -Force -Path $dataDir | Out-Null
  $argumentLine = '--host 127.0.0.1 --port ' + $port + ' --data-dir "' + $dataDir + '"'
  if ($WebRoot) {
    $argumentLine = $argumentLine + ' --web-root "' + $WebRoot + '"'
  }
  $process = $null
  $health = $null
  try {
    $process = Start-Process -FilePath $HubExe -ArgumentList $argumentLine -PassThru -WindowStyle Hidden
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
      $health = Get-RhHubHealth -Port $port
      if ($health.Ok) {
        break
      }
      if ($process.HasExited) {
        break
      }
      Start-Sleep -Milliseconds 250
    }
    $versionOk = $false
    if ($health -and $health.Ok) {
      if (-not $ExpectedVersion) {
        $versionOk = $true
      } else {
        $versionOk = ($health.Version -eq $ExpectedVersion)
      }
    }
    $errorText = ''
    if (-not ($health -and $health.Ok)) {
      if ($process.HasExited) {
        $errorText = 'isolated rh-hub exited with code ' + [string]$process.ExitCode
      } else {
        $errorText = 'isolated rh-hub health check timed out'
      }
    }
    return [pscustomobject]@{
      Executed = $true
      Ok = [bool]($health -and $health.Ok -and $versionOk)
      HealthOk = [bool]($health -and $health.Ok)
      VersionMatch = [bool]$versionOk
      Port = $port
      Version = $(if ($health) { $health.Version } else { '' })
      GitCommit = $(if ($health) { $health.GitCommit } else { '' })
      Error = $errorText
      Body = $(if ($health) { $health.Body } else { '' })
    }
  } finally {
    if ($process -and -not $process.HasExited) {
      try {
        Stop-Process -Id $process.Id -Force -ErrorAction SilentlyContinue
        $process.WaitForExit(5000) | Out-Null
      } catch {
      }
    }
    if (Test-Path -LiteralPath $dataDir) {
      $resolvedData = (Resolve-Path -LiteralPath $dataDir).Path
      $resolvedTemp = (Resolve-Path -LiteralPath $tempRoot).Path
      if ($resolvedData.StartsWith($resolvedTemp, [System.StringComparison]::OrdinalIgnoreCase)) {
        Remove-Item -LiteralPath $resolvedData -Recurse -Force -ErrorAction SilentlyContinue
      }
    }
  }
}

function Get-RhInstallState {
  param(
    [int]$HubPort = 18420,
    [switch]$SkipIsolatedHub,
    [switch]$SkipEventLog
  )
  $evidence = @{}
  $repoRoot = Get-RhRepoRoot

  $installDirRaw = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey $script:RhAppKey -Name 'InstallDir')
  $appPathHklm = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey $script:RhAppKey -Name 'AppPath')
  $appPathHkcu = [string](Get-RhRegistryValue -Hive 'HKCU' -SubKey $script:RhAppKey -Name 'AppPath')
  $installDir = $installDirRaw.TrimEnd('\')
  if (-not $installDir -and $appPathHklm) {
    $installDir = Split-Path -Parent $appPathHklm
  }
  if (-not $installDir) {
    $installDir = Join-Path $env:ProgramFiles 'RenameHub'
  }
  $installPrefix = $installDir.TrimEnd('\') + '\'

  $service = Get-Service -Name $script:RhServiceName -ErrorAction SilentlyContinue
  $scQuery = Invoke-RhCapture -FilePath 'sc.exe' -Arguments @('query', $script:RhServiceName)
  $scQc = Invoke-RhCapture -FilePath 'sc.exe' -Arguments @('qc', $script:RhServiceName)
  $scFailure = Invoke-RhCapture -FilePath 'sc.exe' -Arguments @('qfailure', $script:RhServiceName)
  $evidence['sc-query'] = $scQuery.Text
  $evidence['sc-qc'] = $scQc.Text
  $evidence['sc-qfailure'] = $scFailure.Text

  $serviceKey = 'SYSTEM\CurrentControlSet\Services\' + $script:RhServiceName
  $svcStart = Get-RhRegistryValue -Hive 'HKLM' -SubKey $serviceKey -Name 'Start'
  $svcDelayed = Get-RhRegistryValue -Hive 'HKLM' -SubKey $serviceKey -Name 'DelayedAutostart'
  $svcImagePath = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey $serviceKey -Name 'ImagePath')
  $svcObjectName = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey $serviceKey -Name 'ObjectName')
  $hubExeSetting = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey $script:RhServiceKey -Name 'HubExe')
  $webRootSetting = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey $script:RhServiceKey -Name 'WebRoot')

  $serviceInfo = [pscustomobject]@{
    Exists = ($null -ne $service)
    Status = $(if ($service) { $service.Status.ToString() } else { '' })
    StartType = $(if ($service) { $service.StartType.ToString() } else { '' })
    RegistryStart = $svcStart
    RegistryDelayedAutostart = $svcDelayed
    ImagePath = $svcImagePath
    ObjectName = $svcObjectName
    HubExe = $hubExeSetting
    WebRoot = $webRootSetting
    ScQueryExitCode = $scQuery.ExitCode
    ScQcText = $scQc.Text
    ScFailureText = $scFailure.Text
    ScFailureExitCode = $scFailure.ExitCode
  }

  $clsidHklm = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey $script:RhClsidKey -Name '')
  $dllPath = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey ($script:RhClsidKey + '\InprocServer32') -Name '')
  $threadingModel = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey ($script:RhClsidKey + '\InprocServer32') -Name 'ThreadingModel')
  $clsidHkcu = [string](Get-RhRegistryValue -Hive 'HKCU' -SubKey $script:RhClsidKey -Name '')
  $verbStates = @()
  foreach ($verbKey in $script:RhVerbKeys) {
    $verbStates += [pscustomobject]@{
      Key = $verbKey
      HklmPresent = (Test-RhRegistryKey -Hive 'HKLM' -SubKey $verbKey)
      HklmTitle = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey $verbKey -Name '')
      HklmMuiverb = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey $verbKey -Name 'MUIVerb')
      HklmHandler = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey $verbKey -Name 'ExplorerCommandHandler')
      HkcuPresent = (Test-RhRegistryKey -Hive 'HKCU' -SubKey $verbKey)
      HkcuHandler = [string](Get-RhRegistryValue -Hive 'HKCU' -SubKey $verbKey -Name 'ExplorerCommandHandler')
    }
  }
  $contextMenuInfo = [pscustomobject]@{
    ClsidHklm = $clsidHklm
    ClsidHkcu = $clsidHkcu
    InprocServer32 = $dllPath
    ThreadingModel = $threadingModel
    DllExists = ($dllPath -and (Test-Path -LiteralPath $dllPath -PathType Leaf))
    Verbs = $verbStates
    HkcuClsidPresent = (Test-RhRegistryKey -Hive 'HKCU' -SubKey $script:RhClsidKey)
  }

  $uninstallEntries = @(Get-RhMsiUninstallEntries)
  $kind = 'None'
  $msiEntries = @($uninstallEntries | Where-Object { $_.WindowsInstaller -eq 1 })
  $nsisEntries = @($uninstallEntries | Where-Object { $_.WindowsInstaller -ne 1 })
  if ($msiEntries.Count -gt 0) {
    $kind = 'Msi'
  } elseif ($nsisEntries.Count -gt 0) {
    $kind = 'Nsis'
  } elseif (Test-Path -LiteralPath (Join-Path $installDir 'Uninstall.exe') -PathType Leaf) {
    $kind = 'Nsis'
  }
  $msiProductCode = ''
  if ($msiEntries.Count -gt 0) {
    $msiProductCode = [string]$msiEntries[0].KeyName
  }
  $nsisUninstallString = ''
  if ($nsisEntries.Count -gt 0) {
    $nsisUninstallString = [string]$nsisEntries[0].UninstallString
  }

  $appExe = Join-Path $installDir 'RenameHub.exe'
  $hubExe = Join-Path $installDir 'resources\hub\rh-hub.exe'
  $webRoot = Join-Path $installDir 'resources\hub\web'
  $serviceExe = Join-Path $installDir 'rh-service.exe'
  $shellDll = Join-Path $installDir 'RenameHubShellExt.dll'
  $packageJsonPath = Join-Path $installDir 'resources\app\package.json'
  $installed = (Test-Path -LiteralPath $appExe -PathType Leaf) -or ($null -ne $service) -or ($uninstallEntries.Count -gt 0)
  $installed = [bool]$installed

  $packageJsonVersion = ''
  if (Test-Path -LiteralPath $packageJsonPath -PathType Leaf) {
    try {
      $packageJson = [IO.File]::ReadAllText($packageJsonPath, [Text.Encoding]::UTF8) | ConvertFrom-Json
      $packageJsonVersion = [string]$packageJson.version
    } catch {
      $packageJsonVersion = ''
    }
  }
  $registryVersion = [string](Get-RhRegistryValue -Hive 'HKLM' -SubKey $script:RhAppKey -Name 'Version')
  $displayVersion = ''
  if ($uninstallEntries.Count -gt 0) {
    $displayVersion = [string]$uninstallEntries[0].DisplayVersion
  }
  $version = ''
  foreach ($candidate in @($packageJsonVersion, $registryVersion, $displayVersion)) {
    if ($candidate) {
      $version = $candidate
      break
    }
  }

  $exeFileVersion = ''
  $exeProductVersion = ''
  $serviceFileVersion = ''
  $dllFileVersion = ''
  if (Test-Path -LiteralPath $appExe -PathType Leaf) {
    try {
      $exeInfo = (Get-Item -LiteralPath $appExe).VersionInfo
      $exeFileVersion = [string]$exeInfo.FileVersion
      $exeProductVersion = [string]$exeInfo.ProductVersion
    } catch {
    }
  }
  if (Test-Path -LiteralPath $serviceExe -PathType Leaf) {
    try {
      $serviceFileVersion = [string](Get-Item -LiteralPath $serviceExe).VersionInfo.FileVersion
    } catch {
    }
  }
  if (Test-Path -LiteralPath $shellDll -PathType Leaf) {
    try {
      $dllFileVersion = [string](Get-Item -LiteralPath $shellDll).VersionInfo.FileVersion
    } catch {
    }
  }
  $hubVersionOutput = ''
  if (Test-Path -LiteralPath $hubExe -PathType Leaf) {
    $hubVersionResult = Invoke-RhCapture -FilePath $hubExe -Arguments @('--version')
    $hubVersionOutput = $hubVersionResult.Text
  }

  $keyFiles = @()
  $fileSpecs = @(
    @{ Label = 'RenameHub.exe'; Path = $appExe; Hash = $true },
    @{ Label = 'rh-service.exe'; Path = $serviceExe; Hash = $true },
    @{ Label = 'RenameHubShellExt.dll'; Path = $shellDll; Hash = $true },
    @{ Label = 'resources\app\package.json'; Path = $packageJsonPath; Hash = $true },
    @{ Label = 'resources\hub\rh-hub.exe'; Path = $hubExe; Hash = $true },
    @{ Label = 'resources\hub\web\index.html'; Path = (Join-Path $webRoot 'index.html'); Hash = $false },
    @{ Label = 'scripts\renamehub-service.ps1'; Path = (Join-Path $installDir 'scripts\renamehub-service.ps1'); Hash = $false },
    @{ Label = 'Uninstall.exe'; Path = (Join-Path $installDir 'Uninstall.exe'); Hash = $false }
  )
  foreach ($spec in $fileSpecs) {
    $present = Test-Path -LiteralPath $spec.Path -PathType Leaf
    $hash = ''
    if ($present -and $spec.Hash) {
      try {
        $hash = (Get-FileHash -LiteralPath $spec.Path -Algorithm SHA256).Hash.ToLowerInvariant()
      } catch {
        $hash = ''
      }
    }
    $keyFiles += [pscustomobject]@{
      Label = $spec.Label
      Path = $spec.Path
      Present = $present
      Sha256 = $hash
    }
  }

  $processes = @()
  $allProcesses = @()
  try {
    $allProcesses = @(Get-CimInstance -ClassName Win32_Process -ErrorAction Stop)
  } catch {
    try {
      $allProcesses = @(Get-WmiObject -Class Win32_Process)
    } catch {
      $allProcesses = @()
    }
  }
  foreach ($process in $allProcesses) {
    $name = [string]$process.Name
    if ($script:RhProcessNames -notcontains $name) {
      continue
    }
    $path = [string]$process.ExecutablePath
    $commandLine = [string]$process.CommandLine
    if ($commandLine.Length -gt 400) {
      $commandLine = $commandLine.Substring(0, 400)
    }
    $processes += [pscustomobject]@{
      Name = $name
      ProcessId = [int]$process.ProcessId
      ExecutablePath = $path
      CommandLine = $commandLine
      InInstallDir = [bool]($path -and $path.StartsWith($installPrefix, [System.StringComparison]::OrdinalIgnoreCase))
    }
  }

  $hubHealth = Get-RhHubHealth -Port $HubPort
  $hubListeners = @(Get-RhPortListener -Port $HubPort)
  $listenerInInstallDir = $false
  foreach ($listener in $hubListeners) {
    if ($listener.ExecutablePath -and $listener.ExecutablePath.StartsWith($installPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
      $listenerInInstallDir = $true
    }
  }

  $isolatedHub = $null
  if (-not $SkipIsolatedHub) {
    $isolatedHub = Test-RhHubIsolated -HubExe $hubExe -WebRoot $webRoot -ExpectedVersion $version
  }

  $shortcuts = @()
  $shortcutSpecs = @(
    @{ Label = 'PublicDesktop'; Path = (Join-Path (Join-Path $env:PUBLIC 'Desktop') 'RenameHub.lnk') },
    @{ Label = 'StartMenu'; Path = (Join-Path (Join-Path (Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs') 'RenameHub') 'RenameHub.lnk') },
    @{ Label = 'StartMenuUninstall'; Path = (Join-Path (Join-Path (Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs') 'RenameHub') 'Uninstall RenameHub.lnk') }
  )
  foreach ($spec in $shortcutSpecs) {
    $shortcuts += [pscustomobject]@{
      Label = $spec.Label
      Path = $spec.Path
      Present = (Test-Path -LiteralPath $spec.Path -PathType Leaf)
    }
  }

  $userDataSpecs = @(
    @{ Label = 'AppData'; Path = (Join-Path $env:APPDATA 'RenameHub') },
    @{ Label = 'LocalData'; Path = (Join-Path $env:LOCALAPPDATA 'RenameHub\data') },
    @{ Label = 'ServiceLogs'; Path = (Join-Path $env:ProgramData 'RenameHub\service') }
  )
  $userData = @()
  foreach ($spec in $userDataSpecs) {
    $exists = Test-Path -LiteralPath $spec.Path -PathType Container
    $fileCount = 0
    $totalBytes = 0
    if ($exists) {
      try {
        $files = @(Get-ChildItem -LiteralPath $spec.Path -Recurse -File -ErrorAction SilentlyContinue)
        $fileCount = $files.Count
        $totalBytes = [long](($files | Measure-Object -Property Length -Sum).Sum)
      } catch {
      }
    }
    $userData += [pscustomobject]@{
      Label = $spec.Label
      Path = $spec.Path
      Exists = $exists
      FileCount = $fileCount
      TotalBytes = $totalBytes
    }
  }

  $eventLogText = ''
  if (-not $SkipEventLog) {
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
      $start = (Get-Date).AddHours(-24)
      $scmEvents = @(Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Service Control Manager'; StartTime = $start } -ErrorAction SilentlyContinue |
        Where-Object { $_.Message -match 'RenameHubAgent' } | Select-Object -First 40)
      $lines = @()
      foreach ($event in $scmEvents) {
        $lines += ('[' + $event.TimeCreated.ToString('o') + '] id=' + $event.Id + ' ' + ($event.Message -replace "`r?`n", ' | '))
      }
      $eventLogText += "== Service Control Manager events (last 24h, RenameHubAgent) ==`n"
      if ($lines.Count -gt 0) {
        $eventLogText += (($lines -join "`n") + "`n")
      } else {
        $eventLogText += "(none)`n"
      }
      $appEvents = @(Get-WinEvent -FilterHashtable @{ LogName = 'Application'; StartTime = $start } -ErrorAction SilentlyContinue |
        Where-Object { $_.ProviderName -in @('Application Error', 'Windows Error Reporting') -and $_.Message -match 'RenameHub|explorer\.exe' } | Select-Object -First 20)
      $appLines = @()
      foreach ($event in $appEvents) {
        $appLines += ('[' + $event.TimeCreated.ToString('o') + '] ' + $event.ProviderName + ' id=' + $event.Id + ' ' + ($event.Message -replace "`r?`n", ' | '))
      }
      $eventLogText += "`n== Application crash events mentioning RenameHub/explorer.exe (last 24h) ==`n"
      if ($appLines.Count -gt 0) {
        $eventLogText += (($appLines -join "`n") + "`n")
      } else {
        $eventLogText += "(none)`n"
      }
    } catch {
      $eventLogText = 'event log collection failed: ' + $_.Exception.Message
    } finally {
      $ErrorActionPreference = $previous
    }
  }
  $evidence['eventlog'] = $eventLogText

  $registryText = @()
  foreach ($spec in @(
      @{ Hive = 'HKLM'; Key = $script:RhAppKey },
      @{ Hive = 'HKCU'; Key = $script:RhAppKey },
      @{ Hive = 'HKLM'; Key = $script:RhServiceKey },
      @{ Hive = 'HKLM'; Key = $script:RhClsidKey },
      @{ Hive = 'HKLM'; Key = ($script:RhClsidKey + '\InprocServer32') },
      @{ Hive = 'HKCU'; Key = $script:RhClsidKey }
    )) {
    $registryText += ('### ' + $spec.Hive + '\' + $spec.Key)
    $registryText += (Get-RhRegistryDumpText -Hive $spec.Hive -SubKey $spec.Key)
    $registryText += ''
  }
  foreach ($verbKey in $script:RhVerbKeys) {
    $registryText += ('### HKLM\' + $verbKey)
    $registryText += (Get-RhRegistryDumpText -Hive 'HKLM' -SubKey $verbKey)
    $registryText += ('### HKCU\' + $verbKey)
    $registryText += (Get-RhRegistryDumpText -Hive 'HKCU' -SubKey $verbKey)
    $registryText += ''
  }
  $registryText += '### HKLM\Software\Microsoft\Windows\CurrentVersion\Uninstall\* (DisplayName like RenameHub*)'
  foreach ($entry in $uninstallEntries) {
    $registryText += (Get-RhRegistryDumpText -Hive 'HKLM' -SubKey ($entry.RegistryPath -replace '^HKLM\\', ''))
    $registryText += ''
  }
  $evidence['registry'] = ($registryText -join "`n")

  $processText = @()
  foreach ($process in $processes) {
    $processText += ($process.Name + ' pid=' + $process.ProcessId + ' inInstallDir=' + $process.InInstallDir + ' path=' + $process.ExecutablePath + ' cmd=' + $process.CommandLine)
  }
  if ($processes.Count -eq 0) {
    $processText += '(no RenameHub/rh-hub/rh-service processes)'
  }
  $processText += ''
  $processText += '== listeners on Hub port ' + $HubPort + ' =='
  if ($hubListeners.Count -gt 0) {
    foreach ($listener in $hubListeners) {
      $processText += ($listener.LocalAddress + ':' + $listener.LocalPort + ' pid=' + $listener.ProcessId + ' name=' + $listener.ProcessName + ' path=' + $listener.ExecutablePath)
    }
  } else {
    $processText += '(none)'
  }
  $evidence['processes'] = ($processText -join "`n")

  $filesText = @()
  foreach ($file in $keyFiles) {
    $filesText += ($file.Label + ' present=' + $file.Present + ' sha256=' + $file.Sha256 + ' path=' + $file.Path)
  }
  $filesText += ''
  $filesText += 'package.json version: ' + $packageJsonVersion
  $filesText += 'HKLM Software\RenameHub Version: ' + $registryVersion
  $filesText += 'Uninstall DisplayVersion: ' + $displayVersion
  $filesText += 'RenameHub.exe FileVersion: ' + $exeFileVersion
  $filesText += 'RenameHub.exe ProductVersion: ' + $exeProductVersion
  $filesText += 'rh-service.exe FileVersion: ' + $serviceFileVersion
  $filesText += 'RenameHubShellExt.dll FileVersion: ' + $dllFileVersion
  $filesText += 'rh-hub.exe --version: ' + $hubVersionOutput
  $evidence['files'] = ($filesText -join "`n")

  $shortcutText = @()
  foreach ($shortcut in $shortcuts) {
    $shortcutText += ($shortcut.Label + ' present=' + $shortcut.Present + ' path=' + $shortcut.Path)
  }
  $evidence['shortcuts'] = ($shortcutText -join "`n")

  $userDataText = @()
  foreach ($item in $userData) {
    $userDataText += ($item.Label + ' exists=' + $item.Exists + ' files=' + $item.FileCount + ' bytes=' + $item.TotalBytes + ' path=' + $item.Path)
  }
  $evidence['userdata'] = ($userDataText -join "`n")

  $logsText = @()
  $serviceLog = Join-Path $env:ProgramData 'RenameHub\service\service.log'
  if (Test-Path -LiteralPath $serviceLog -PathType Leaf) {
    $tail = @(Get-Content -LiteralPath $serviceLog -Tail 120 -ErrorAction SilentlyContinue)
    $logsText += '== service.log (tail 120) =='
    $logsText += ($tail -join "`n")
  } else {
    $logsText += '== service.log == (not found)'
  }
  $desktopLog = Join-Path $env:APPDATA 'RenameHub\logs\desktop.log'
  if (Test-Path -LiteralPath $desktopLog -PathType Leaf) {
    $tail = @(Get-Content -LiteralPath $desktopLog -Tail 120 -ErrorAction SilentlyContinue)
    $logsText += ''
    $logsText += '== desktop.log (tail 120) =='
    $logsText += ($tail -join "`n")
  } else {
    $logsText += ''
    $logsText += '== desktop.log == (not found)'
  }
  $evidence['logs'] = ($logsText -join "`n")

  $state = [pscustomobject]@{
    CapturedAt = (Get-Date).ToString('o')
    Installed = $installed
    Kind = $kind
    InstallDir = $installDir
    MsiProductCode = $msiProductCode
    NsisUninstallString = $nsisUninstallString
    Version = $version
    PackageJsonVersion = $packageJsonVersion
    RegistryVersion = $registryVersion
    UninstallDisplayVersion = $displayVersion
    ExeFileVersion = $exeFileVersion
    ExeProductVersion = $exeProductVersion
    HubVersionOutput = $hubVersionOutput
    AppPathHklm = $appPathHklm
    AppPathHkcu = $appPathHkcu
    Service = $serviceInfo
    ContextMenu = $contextMenuInfo
    UninstallEntries = $uninstallEntries
    Processes = $processes
    HubHealth = $hubHealth
    HubListeners = $hubListeners
    HubListenerInInstallDir = $listenerInInstallDir
    IsolatedHub = $isolatedHub
    Shortcuts = $shortcuts
    UserData = $userData
    KeyFiles = $keyFiles
    Evidence = $evidence
  }
  return $state
}

function Save-RhStateEvidence {
  param(
    [string]$Directory,
    [string]$Label,
    [object]$State
  )
  if (-not (Test-Path -LiteralPath $Directory -PathType Container)) {
    New-Item -ItemType Directory -Force -Path $Directory | Out-Null
  }
  $written = @()
  $jsonPath = Join-Path $Directory ($Label + '-state.json')
  $stateForJson = $State | Select-Object -Property * -ExcludeProperty Evidence
  Save-RhJsonFile -Path $jsonPath -Value $stateForJson
  $written += $jsonPath
  foreach ($key in $State.Evidence.Keys) {
    $path = Join-Path $Directory ($Label + '-' + $key + '.txt')
    Save-RhTextFile -Path $path -Content ([string]$State.Evidence[$key])
    $written += $path
  }
  if ($State.HubHealth) {
    $path = Join-Path $Directory ($Label + '-hub-health.json')
    Save-RhJsonFile -Path $path -Value $State.HubHealth
    $written += $path
  }
  if ($State.IsolatedHub) {
    $path = Join-Path $Directory ($Label + '-isolated-hub.json')
    Save-RhJsonFile -Path $path -Value $State.IsolatedHub
    $written += $path
  }
  return $written
}

function New-RhCheckList {
  # The unary comma prevents PowerShell from unrolling the empty ArrayList to
  # $null when the function result is assigned.
  return ,(New-Object System.Collections.ArrayList)
}

function Add-RhCheck {
  param(
    [System.Collections.ArrayList]$Checks,
    [string]$Id,
    [string]$Area,
    [string]$Description,
    [ValidateSet('PASS', 'FAIL', 'WARN', 'SKIP', 'INFO')]
    [string]$Status,
    [string]$Detail = ''
  )
  [void]$Checks.Add([pscustomobject]@{
      Id = $Id
      Area = $Area
      Description = $Description
      Status = $Status
      Detail = $Detail
    })
}

function Get-RhCheckCounts {
  param([System.Collections.ArrayList]$Checks)
  $counts = [ordered]@{
    PASS = 0
    FAIL = 0
    WARN = 0
    SKIP = 0
    INFO = 0
  }
  foreach ($check in $Checks) {
    if ($counts.Contains($check.Status)) {
      $counts[$check.Status] = [int]$counts[$check.Status] + 1
    }
  }
  return $counts
}

function Write-RhSummaryMarkdown {
  param(
    [string]$Path,
    [string]$Title,
    [object]$Environment,
    [System.Collections.ArrayList]$Checks,
    [string[]]$Notes = @(),
    [object]$Metadata = $null
  )
  $counts = Get-RhCheckCounts -Checks $Checks
  $overall = 'PASS'
  if ($counts.FAIL -gt 0) {
    $overall = 'FAIL'
  }
  $lines = New-Object System.Collections.Generic.List[string]
  $lines.Add('# ' + $Title)
  $lines.Add('')
  $lines.Add('| Item | Value |')
  $lines.Add('|---|---|')
  $lines.Add('| Overall | **' + $overall + '** |')
  $lines.Add('| Timestamp | ' + $Environment.Timestamp + ' |')
  $lines.Add('| Machine / user | ' + $Environment.ComputerName + ' / ' + $Environment.UserName + ' |')
  $lines.Add('| OS | ' + $Environment.OsCaption + ' ' + $Environment.OsVersion + ' (build ' + $Environment.OsBuild + ') |')
  $lines.Add('| PowerShell | ' + $Environment.PowerShellVersion + ' (' + $Environment.PowerShellEdition + '), admin=' + $Environment.IsAdministrator + ' |')
  $lines.Add('| Repo VERSION | ' + $Environment.RepoVersion + ' |')
  $lines.Add('| Git | ' + $Environment.GitBranch + ' @ ' + $Environment.GitCommit + ' (dirty files: ' + $Environment.GitDirtyFiles + ') |')
  $lines.Add('| Hub port | ' + $Environment.HubPort + ' |')
  if ($Metadata) {
    if ($Metadata -is [System.Collections.IDictionary]) {
      foreach ($key in $Metadata.Keys) {
        $lines.Add('| ' + [string]$key + ' | ' + [string]$Metadata[$key] + ' |')
      }
    } else {
      foreach ($property in $Metadata.PSObject.Properties) {
        $lines.Add('| ' + $property.Name + ' | ' + [string]$property.Value + ' |')
      }
    }
  }
  $lines.Add('')
  $lines.Add('## Checks (' + $counts.PASS + ' PASS / ' + $counts.FAIL + ' FAIL / ' + $counts.WARN + ' WARN / ' + $counts.SKIP + ' SKIP / ' + $counts.INFO + ' INFO)')
  $lines.Add('')
  $lines.Add('| ID | Area | Check | Status | Detail |')
  $lines.Add('|---|---|---|---|---|')
  foreach ($check in $Checks) {
    $detail = ([string]$check.Detail) -replace '\|', '\|' -replace "`r?`n", ' '
    $lines.Add('| ' + $check.Id + ' | ' + $check.Area + ' | ' + $check.Description + ' | ' + $check.Status + ' | ' + $detail + ' |')
  }
  if ($Notes -and $Notes.Count -gt 0) {
    $lines.Add('')
    $lines.Add('## Notes and limitations')
    $lines.Add('')
    foreach ($note in $Notes) {
      $lines.Add('- ' + $note)
    }
  }
  $lines.Add('')
  $lines.Add('Evidence generated locally by scripts/install-verify-common.ps1. Tokens, passwords and cookies are never collected.')
  $lines.Add('')
  Save-RhTextFile -Path $Path -Content ($lines -join "`n")
}

function Save-RhResultJson {
  param(
    [string]$Path,
    [string]$Title,
    [string]$Mode,
    [object]$Environment,
    [System.Collections.ArrayList]$Checks,
    [object]$Data = $null,
    [string[]]$Notes = @()
  )
  $counts = Get-RhCheckCounts -Checks $Checks
  $overall = 'PASS'
  if ($counts.FAIL -gt 0) {
    $overall = 'FAIL'
  }
  $result = [pscustomobject]@{
    Title = $Title
    Mode = $Mode
    Overall = $overall
    Counts = $counts
    Environment = $Environment
    Checks = @($Checks)
    Data = $Data
    Notes = @($Notes)
  }
  Save-RhJsonFile -Path $Path -Value $result
}

function Wait-RhCondition {
  param(
    [scriptblock]$Condition,
    [int]$TimeoutSeconds = 120,
    [int]$IntervalMilliseconds = 1000
  )
  $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
  while ((Get-Date) -lt $deadline) {
    try {
      if (& $Condition) {
        return $true
      }
    } catch {
    }
    Start-Sleep -Milliseconds $IntervalMilliseconds
  }
  return $false
}

function Install-RhPackage {
  param(
    [object]$Package,
    [string]$InstallDir = '',
    [string]$LogPath = '',
    [switch]$Reinstall
  )
  $kind = $Package.Kind
  $started = Get-Date
  if ($kind -eq 'Nsis') {
    $argumentLine = '/S'
    if ($InstallDir) {
      # NSIS requires /D= to be the last argument and unquoted; it consumes the
      # rest of the command line, so spaces are preserved.
      $argumentLine = $argumentLine + ' /D=' + $InstallDir.TrimEnd('\')
    }
    $process = Start-Process -FilePath $Package.Path -ArgumentList $argumentLine -PassThru -Wait
    $code = $process.ExitCode
    $success = ($code -eq 0)
    return [pscustomobject]@{
      Kind = 'Nsis'
      Command = ($Package.Path + ' ' + $argumentLine)
      ExitCode = [int]$code
      Success = $success
      RebootRequired = $false
      LogPath = ''
      DurationSeconds = [math]::Round(((Get-Date) - $started).TotalSeconds, 1)
      Note = ''
    }
  }
  if ($kind -eq 'Msi') {
    if (-not $LogPath) {
      throw 'A log path is required for MSI installs.'
    }
    $argumentLine = '/i "' + $Package.Path + '" /qn /norestart /l*v "' + $LogPath + '"'
    if ($InstallDir) {
      $argumentLine = $argumentLine + ' INSTALLFOLDER="' + $InstallDir.TrimEnd('\') + '"'
    }
    if ($Reinstall) {
      $argumentLine = $argumentLine + ' REINSTALL=ALL REINSTALLMODE=vomus'
    }
    $process = Start-Process -FilePath 'msiexec.exe' -ArgumentList $argumentLine -PassThru -Wait
    $code = [int]$process.ExitCode
    $success = ($code -eq 0) -or ($code -eq 3010) -or ($code -eq 1641)
    $note = ''
    if ($code -eq 1603) {
      $note = 'fatal error during installation (1603)'
    } elseif ($code -eq 1638) {
      $note = 'another version is already installed (1638); downgrade blocked by MSI MajorUpgrade'
    } elseif ($code -eq 1618) {
      $note = 'another installation is in progress (1618)'
    } elseif ($code -eq 3010 -or $code -eq 1641) {
      $note = 'success; reboot required/initiated'
    }
    return [pscustomobject]@{
      Kind = 'Msi'
      Command = ('msiexec.exe ' + $argumentLine)
      ExitCode = $code
      Success = $success
      RebootRequired = ($code -eq 3010) -or ($code -eq 1641)
      LogPath = $LogPath
      DurationSeconds = [math]::Round(((Get-Date) - $started).TotalSeconds, 1)
      Note = $note
    }
  }
  throw ('Unsupported package kind: ' + $kind)
}

function Uninstall-RhCurrentInstallation {
  param(
    [object]$State,
    [string]$LogPath = '',
    [int]$TimeoutSeconds = 180
  )
  $started = Get-Date
  if (-not $State.Installed) {
    return [pscustomobject]@{
      Kind = 'None'
      Command = ''
      ExitCode = 0
      Success = $true
      LogPath = ''
      DurationSeconds = 0
      Note = 'RenameHub is not installed; nothing to uninstall.'
    }
  }
  if ($State.Kind -eq 'Msi') {
    $target = $State.MsiProductCode
    if (-not $target) {
      throw 'MSI product code was not found in the uninstall registry; cannot uninstall safely.'
    }
    if (-not $LogPath) {
      throw 'A log path is required for MSI uninstalls.'
    }
    $argumentLine = '/x "' + $target + '" /qn /norestart /l*v "' + $LogPath + '"'
    $process = Start-Process -FilePath 'msiexec.exe' -ArgumentList $argumentLine -PassThru -Wait
    $code = [int]$process.ExitCode
    $success = ($code -eq 0) -or ($code -eq 3010) -or ($code -eq 1641)
    $note = ''
    if ($code -eq 1605) {
      $note = 'product is not installed (1605)'
    } elseif ($code -eq 1603) {
      $note = 'fatal error during uninstall (1603)'
    }
    return [pscustomobject]@{
      Kind = 'Msi'
      Command = ('msiexec.exe ' + $argumentLine)
      ExitCode = $code
      Success = $success
      LogPath = $LogPath
      DurationSeconds = [math]::Round(((Get-Date) - $started).TotalSeconds, 1)
      Note = $note
    }
  }
  if ($State.Kind -eq 'Nsis') {
    $uninstaller = Join-Path $State.InstallDir 'Uninstall.exe'
    if (-not (Test-Path -LiteralPath $uninstaller -PathType Leaf)) {
      $candidate = ''
      if ($State.NsisUninstallString) {
        if ($State.NsisUninstallString -match '^\s*"([^"]+)"') {
          $candidate = $Matches[1]
        } else {
          $candidate = $State.NsisUninstallString.Trim()
        }
      }
      if ($candidate -and (Test-Path -LiteralPath $candidate -PathType Leaf)) {
        $uninstaller = $candidate
      } else {
        throw ('NSIS uninstaller was not found in ' + $State.InstallDir)
      }
    }
    $process = Start-Process -FilePath $uninstaller -ArgumentList '/S' -PassThru -Wait
    $code = [int]$process.ExitCode
    $success = ($code -eq 0)
    # NSIS copies the uninstaller to %TEMP% and returns before cleanup ends.
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
      $stillInstalled = (Test-Path -LiteralPath (Join-Path $State.InstallDir 'RenameHub.exe') -PathType Leaf)
      $service = Get-Service -Name $script:RhServiceName -ErrorAction SilentlyContinue
      if ((-not $stillInstalled) -and ($null -eq $service)) {
        break
      }
      Start-Sleep -Milliseconds 1000
    }
    return [pscustomobject]@{
      Kind = 'Nsis'
      Command = ('"' + $uninstaller + '" /S')
      ExitCode = $code
      Success = $success
      LogPath = ''
      DurationSeconds = [math]::Round(((Get-Date) - $started).TotalSeconds, 1)
      Note = 'NSIS uninstaller runs asynchronously; caller waits for cleanup.'
    }
  }
  throw ('Unsupported installation kind: ' + $State.Kind)
}

function Wait-RhInstallReady {
  param(
    [string]$InstallDir,
    [int]$HubPort = 18420,
    [int]$TimeoutSeconds = 240
  )
  $appExe = Join-Path $InstallDir 'RenameHub.exe'
  $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
  while ((Get-Date) -lt $deadline) {
    $service = Get-Service -Name $script:RhServiceName -ErrorAction SilentlyContinue
    if (($null -ne $service) -and ($service.Status.ToString() -eq 'Running') -and
      (Test-Path -LiteralPath $appExe -PathType Leaf)) {
      $health = Get-RhHubHealth -Port $HubPort
      if ($health.Ok) {
        return $true
      }
    }
    Start-Sleep -Milliseconds 1500
  }
  return $false
}

function Wait-RhUninstallClean {
  param(
    [string]$InstallDir,
    [int]$TimeoutSeconds = 180
  )
  $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
  while ((Get-Date) -lt $deadline) {
    $service = Get-Service -Name $script:RhServiceName -ErrorAction SilentlyContinue
    if (($null -eq $service) -and (-not (Test-Path -LiteralPath (Join-Path $InstallDir 'RenameHub.exe') -PathType Leaf))) {
      return $true
    }
    Start-Sleep -Milliseconds 1000
  }
  return $false
}

function Add-RhInstalledChecks {
  param(
    [System.Collections.ArrayList]$Checks,
    [object]$State,
    [string]$Prefix,
    [string]$ExpectedVersion = '',
    [string]$ExpectedKind = ''
  )
  $version = $ExpectedVersion
  if (-not $version) {
    $version = $State.Version
  }
  $kind = $ExpectedKind
  if (-not $kind) {
    $kind = $State.Kind
  }
  $installDir = $State.InstallDir
  $installPrefix = $installDir.TrimEnd('\') + '\'
  $appExe = Join-Path $installDir 'RenameHub.exe'
  $serviceExe = Join-Path $installDir 'rh-service.exe'
  $shellDll = Join-Path $installDir 'RenameHubShellExt.dll'
  $hubExe = Join-Path $installDir 'resources\hub\rh-hub.exe'
  $webRoot = Join-Path $installDir 'resources\hub\web'
  $packageJson = Join-Path $installDir 'resources\app\package.json'

  Add-RhCheck -Checks $Checks -Id ($Prefix + '-INSTALLED') -Area 'Install' -Description 'RenameHub installation is present' -Status $(if ($State.Installed) { 'PASS' } else { 'FAIL' }) -Detail ('installDir=' + $installDir + ' kind=' + $State.Kind)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-KIND') -Area 'Install' -Description 'Installation kind matches the package' -Status $(if ($kind -and $State.Kind -eq $kind) { 'PASS' } else { 'FAIL' }) -Detail ('expected=' + $kind + ' actual=' + $State.Kind + ' msiProduct=' + $State.MsiProductCode)

  Add-RhCheck -Checks $Checks -Id ($Prefix + '-SERVICE-EXISTS') -Area 'Service' -Description 'RenameHubAgent service is registered' -Status $(if ($State.Service.Exists) { 'PASS' } else { 'FAIL' }) -Detail ('sc query exit=' + $State.Service.ScQueryExitCode)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-SERVICE-RUNNING') -Area 'Service' -Description 'RenameHubAgent service is running' -Status $(if ($State.Service.Status -eq 'Running') { 'PASS' } else { 'FAIL' }) -Detail ('status=' + $State.Service.Status)
  $delayedOk = ($State.Service.RegistryStart -eq 2) -and ($State.Service.RegistryDelayedAutostart -eq 1)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-SERVICE-START') -Area 'Service' -Description 'Service uses delayed automatic start' -Status $(if ($delayedOk) { 'PASS' } else { 'FAIL' }) -Detail ('Start=' + [string]$State.Service.RegistryStart + ' DelayedAutostart=' + [string]$State.Service.RegistryDelayedAutostart)
  $failureText = [string]$State.Service.ScFailureText
  $recoveryOk = ($failureText -match 'RESTART\s*--\s*Delay\s*=\s*5000') -and ($failureText -match 'RESTART\s*--\s*Delay\s*=\s*10000') -and ($failureText -match 'RESTART\s*--\s*Delay\s*=\s*30000')
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-SERVICE-RECOVERY') -Area 'Service' -Description 'SCM failure actions restart 3 times (5s/10s/30s)' -Status $(if ($recoveryOk) { 'PASS' } else { 'FAIL' }) -Detail ('sc qfailure exit=' + $State.Service.ScFailureExitCode)
  $imageOk = ($State.Service.ImagePath -and ($State.Service.ImagePath.Trim('"') -like ($serviceExe + '*')))
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-SERVICE-BINARY') -Area 'Service' -Description 'Service binary points into the install directory' -Status $(if ($imageOk) { 'PASS' } else { 'FAIL' }) -Detail ('ImagePath=' + $State.Service.ImagePath)
  $hubRegOk = ($State.Service.HubExe -eq $hubExe) -and ($State.Service.WebRoot -eq $webRoot) -and (Test-Path -LiteralPath $hubExe -PathType Leaf) -and (Test-Path -LiteralPath (Join-Path $webRoot 'index.html') -PathType Leaf)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-SERVICE-HUB-REG') -Area 'Service' -Description 'HubExe/WebRoot registry values point to existing files' -Status $(if ($hubRegOk) { 'PASS' } else { 'FAIL' }) -Detail ('HubExe=' + $State.Service.HubExe + ' WebRoot=' + $State.Service.WebRoot)

  $appHklmOk = ($State.AppPathHklm -eq $appExe)
  $appHkcuOk = ($State.AppPathHkcu -eq $appExe)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-APPPATH-HKLM') -Area 'Registry' -Description 'HKLM AppPath points to installed RenameHub.exe' -Status $(if ($appHklmOk) { 'PASS' } else { 'FAIL' }) -Detail ('AppPath=' + $State.AppPathHklm)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-APPPATH-HKCU') -Area 'Registry' -Description 'HKCU AppPath points to installed RenameHub.exe' -Status $(if ($appHkcuOk) { 'PASS' } else { 'FAIL' }) -Detail ('AppPath=' + $State.AppPathHkcu)

  $clsidOk = ($State.ContextMenu.ClsidHklm -eq 'RenameHub Shell Extension') -and ($State.ContextMenu.InprocServer32 -eq $shellDll) -and ($State.ContextMenu.ThreadingModel -eq 'Apartment') -and $State.ContextMenu.DllExists
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-CONTEXT-CLSID') -Area 'ContextMenu' -Description 'HKLM COM CLSID and InprocServer32 point to installed shell extension' -Status $(if ($clsidOk) { 'PASS' } else { 'FAIL' }) -Detail ('CLSID=' + $State.ContextMenu.ClsidHklm + ' DLL=' + $State.ContextMenu.InprocServer32 + ' ThreadingModel=' + $State.ContextMenu.ThreadingModel)
  $verbsOk = $true
  $verbDetail = @()
  foreach ($verb in $State.ContextMenu.Verbs) {
    $titleOk = ($verb.HklmTitle -and $verb.HklmMuiverb -and ($verb.HklmTitle -eq $verb.HklmMuiverb))
    $handlerOk = ($verb.HklmHandler -eq $script:RhShellClsid)
    if (-not ($verb.HklmPresent -and $titleOk -and $handlerOk)) {
      $verbsOk = $false
    }
    $verbDetail += ($verb.Key + ' present=' + $verb.HklmPresent + ' handler=' + $verb.HklmHandler)
  }
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-CONTEXT-VERBS') -Area 'ContextMenu' -Description 'HKLM file/folder/drive verbs use the shell extension handler' -Status $(if ($verbsOk) { 'PASS' } else { 'FAIL' }) -Detail ($verbDetail -join '; ')
  $hkcuMenuPresent = $State.ContextMenu.HkcuClsidPresent -or (@($State.ContextMenu.Verbs | Where-Object { $_.HkcuPresent }).Count -gt 0)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-CONTEXT-HKCU-CLEAN') -Area 'ContextMenu' -Description 'No stale per-user (HKCU) context menu registration' -Status $(if (-not $hkcuMenuPresent) { 'PASS' } else { 'FAIL' }) -Detail ('HKCU CLSID present=' + $State.ContextMenu.HkcuClsidPresent)

  $entries = @($State.UninstallEntries)
  $entryOk = ($entries.Count -eq 1)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-UNINSTALL-ENTRIES') -Area 'Uninstall' -Description 'Exactly one RenameHub uninstall entry exists' -Status $(if ($entryOk) { 'PASS' } else { 'FAIL' }) -Detail ('count=' + $entries.Count + ' entries=' + (($entries | ForEach-Object { $_.KeyName + '(' + $_.DisplayVersion + ')' }) -join ','))
  $entryKindOk = $false
  if ($entries.Count -eq 1) {
    if ($kind -eq 'Msi') {
      $entryKindOk = ($entries[0].WindowsInstaller -eq 1)
    } elseif ($kind -eq 'Nsis') {
      $entryKindOk = ($entries[0].WindowsInstaller -ne 1)
    }
  }
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-UNINSTALL-KIND') -Area 'Uninstall' -Description 'Uninstall entry matches the installation kind' -Status $(if ($entryKindOk) { 'PASS' } else { 'FAIL' }) -Detail ('expected=' + $kind)

  $filesOk = $true
  $missing = @()
  foreach ($required in @($appExe, $serviceExe, $shellDll, $hubExe, (Join-Path $webRoot 'index.html'), $packageJson, (Join-Path $installDir 'scripts\renamehub-service.ps1'))) {
    if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
      $filesOk = $false
      $missing += $required
    }
  }
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-FILES') -Area 'Install' -Description 'Required installed files are present' -Status $(if ($filesOk) { 'PASS' } else { 'FAIL' }) -Detail $(if ($missing.Count -gt 0) { 'missing=' + ($missing -join ', ') } else { 'all required files present' })

  $fileVersionOk = $true
  $versionDetail = @()
  if ($version) {
    $versionDetail += ('expected=' + $version)
    $versionDetail += ('package.json=' + $State.PackageJsonVersion)
    $versionDetail += ('exeFile=' + $State.ExeFileVersion)
    $versionDetail += ('registry=' + $State.RegistryVersion)
    $versionDetail += ('display=' + $State.UninstallDisplayVersion)
    if ($State.PackageJsonVersion -ne $version) { $fileVersionOk = $false }
    if ($State.ExeFileVersion -and ($State.ExeFileVersion -ne $version)) { $fileVersionOk = $false }
    if ($State.RegistryVersion -and ($State.RegistryVersion -ne $version)) { $fileVersionOk = $false }
    if ($State.UninstallDisplayVersion -and ($State.UninstallDisplayVersion -ne $version)) { $fileVersionOk = $false }
  }
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-VERSION-FILES') -Area 'Version' -Description 'Installed file/registry versions match the package version' -Status $(if ($version -and $fileVersionOk) { 'PASS' } else { 'FAIL' }) -Detail ($versionDetail -join '; ')

  $health = $State.HubHealth
  $healthOk = ($health.Ok -eq $true)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-HUB-HEALTH') -Area 'Hub' -Description 'Local Hub health endpoint is OK' -Status $(if ($healthOk) { 'PASS' } else { 'FAIL' }) -Detail ('url=' + $health.Url + ' version=' + $health.Version + ' commit=' + $health.GitCommit + ' error=' + $health.Error)
  if ($version) {
    $healthVersionOk = $healthOk -and ($health.Version -eq $version)
    Add-RhCheck -Checks $Checks -Id ($Prefix + '-HUB-VERSION') -Area 'Version' -Description 'Running Hub version matches the package version' -Status $(if ($healthVersionOk) { 'PASS' } else { 'FAIL' }) -Detail ('expected=' + $version + ' actual=' + $health.Version)
  }
  $listenerOk = $State.HubListenerInInstallDir
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-HUB-LISTENER') -Area 'Hub' -Description 'Hub port is served by the installed rh-hub.exe' -Status $(if ($listenerOk) { 'PASS' } else { 'FAIL' }) -Detail ('listeners=' + (($State.HubListeners | ForEach-Object { $_.LocalAddress + ':' + $_.LocalPort + ' pid=' + $_.ProcessId + ' path=' + $_.ExecutablePath }) -join '; '))

  if ($State.IsolatedHub) {
    $isolatedOk = $State.IsolatedHub.Ok
    Add-RhCheck -Checks $Checks -Id ($Prefix + '-HUB-ISOLATED') -Area 'Hub' -Description 'Installed rh-hub.exe passes an isolated health/version check' -Status $(if ($isolatedOk) { 'PASS' } else { 'FAIL' }) -Detail ('port=' + $State.IsolatedHub.Port + ' version=' + $State.IsolatedHub.Version + ' error=' + $State.IsolatedHub.Error)
  } else {
    Add-RhCheck -Checks $Checks -Id ($Prefix + '-HUB-ISOLATED') -Area 'Hub' -Description 'Installed rh-hub.exe passes an isolated health/version check' -Status 'SKIP' -Detail 'isolated check skipped by switch'
  }

  $desktopLnk = @($State.Shortcuts | Where-Object { $_.Label -eq 'PublicDesktop' })[0]
  $startLnk = @($State.Shortcuts | Where-Object { $_.Label -eq 'StartMenu' })[0]
  $shortcutOk = ($desktopLnk -and $desktopLnk.Present) -and ($startLnk -and $startLnk.Present)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-SHORTCUTS') -Area 'Shortcuts' -Description 'Public desktop and Start Menu shortcuts exist' -Status $(if ($shortcutOk) { 'PASS' } else { 'FAIL' }) -Detail ('desktop=' + $(if ($desktopLnk) { $desktopLnk.Present } else { $false }) + ' startMenu=' + $(if ($startLnk) { $startLnk.Present } else { $false }))

  $inDir = @($State.Processes | Where-Object { $_.InInstallDir })
  $serviceList = @(Get-Service -Name 'RenameHub*' -ErrorAction SilentlyContinue | Where-Object { $null -ne $_ })
  $serviceCount = $serviceList.Count
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-SERVICE-SINGLE') -Area 'Service' -Description 'Exactly one RenameHub* service is registered' -Status $(if ($serviceCount -eq 1) { 'PASS' } else { 'FAIL' }) -Detail ('count=' + $serviceCount)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-PROCESSES') -Area 'Process' -Description 'Processes from the install directory' -Status 'INFO' -Detail ('count=' + $inDir.Count + ' ' + (($inDir | ForEach-Object { $_.Name + '(' + $_.ProcessId + ')' }) -join ', '))
}

function Add-RhUninstalledChecks {
  param(
    [System.Collections.ArrayList]$Checks,
    [object]$State,
    [object]$Baseline,
    [string]$Prefix
  )
  $installDir = ''
  if ($Baseline -and $Baseline.InstallDir) {
    $installDir = $Baseline.InstallDir
  } elseif ($State -and $State.InstallDir) {
    $installDir = $State.InstallDir
  }
  $installPrefix = $installDir.TrimEnd('\') + '\'
  $serviceRegKey = 'SYSTEM\CurrentControlSet\Services\' + $script:RhServiceName

  $serviceGone = (-not $State.Service.Exists) -and (-not (Test-RhRegistryKey -Hive 'HKLM' -SubKey $serviceRegKey))
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-SERVICE-REMOVED') -Area 'Service' -Description 'RenameHubAgent service and its SCM key are removed' -Status $(if ($serviceGone) { 'PASS' } else { 'FAIL' }) -Detail ('serviceExists=' + $State.Service.Exists + ' status=' + $State.Service.Status)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-SERVICE-CONFIG-REMOVED') -Area 'Service' -Description 'HKLM Software\RenameHubAgent configuration is removed' -Status $(if (-not (Test-RhRegistryKey -Hive 'HKLM' -SubKey $script:RhServiceKey)) { 'PASS' } else { 'FAIL' }) -Detail ('key=' + $script:RhServiceKey)

  $entryCount = @($State.UninstallEntries).Count
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-UNINSTALL-ENTRY-REMOVED') -Area 'Uninstall' -Description 'No RenameHub uninstall entry remains' -Status $(if ($entryCount -eq 0) { 'PASS' } else { 'FAIL' }) -Detail ('count=' + $entryCount + ' entries=' + (($State.UninstallEntries | ForEach-Object { $_.KeyName + '(' + $_.DisplayVersion + ')' }) -join ','))

  $menuPresent = $State.ContextMenu.HkcuClsidPresent -or ($State.ContextMenu.ClsidHklm -ne '') -or (@($State.ContextMenu.Verbs | Where-Object { $_.HklmPresent -or $_.HkcuPresent }).Count -gt 0)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-CONTEXT-REMOVED') -Area 'ContextMenu' -Description 'HKLM and HKCU context menu registrations are removed' -Status $(if (-not $menuPresent) { 'PASS' } else { 'FAIL' }) -Detail ('HKLM CLSID=' + $State.ContextMenu.ClsidHklm + ' HKCU CLSID=' + $State.ContextMenu.ClsidHkcu)

  $appPathPresent = ($State.AppPathHklm -ne '') -or ($State.AppPathHkcu -ne '')
  $appKeyPresent = (Test-RhRegistryKey -Hive 'HKLM' -SubKey $script:RhAppKey) -or (Test-RhRegistryKey -Hive 'HKCU' -SubKey $script:RhAppKey)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-APPPATH-REMOVED') -Area 'Registry' -Description 'AppPath and Software\RenameHub registration are removed' -Status $(if ((-not $appPathPresent) -and (-not $appKeyPresent)) { 'PASS' } else { 'FAIL' }) -Detail ('HKLM AppPath=' + $State.AppPathHklm + ' HKCU AppPath=' + $State.AppPathHkcu + ' HKLM key=' + (Test-RhRegistryKey -Hive 'HKLM' -SubKey $script:RhAppKey) + ' HKCU key=' + (Test-RhRegistryKey -Hive 'HKCU' -SubKey $script:RhAppKey))

  $dirExists = Test-Path -LiteralPath $installDir -PathType Container
  $fileCount = 0
  if ($dirExists) {
    try {
      $fileCount = @(Get-ChildItem -LiteralPath $installDir -Recurse -File -ErrorAction SilentlyContinue).Count
    } catch {
      $fileCount = -1
    }
  }
  $dirStatus = 'PASS'
  $dirDetail = 'installDir=' + $installDir + ' exists=' + $dirExists + ' files=' + $fileCount
  if ($dirExists -and $fileCount -gt 0) {
    $dirStatus = 'FAIL'
  } elseif ($dirExists -and $fileCount -eq 0) {
    $dirStatus = 'WARN'
    $dirDetail = $dirDetail + ' (empty directory remains)'
  }
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-INSTALL-DIR-REMOVED') -Area 'Files' -Description 'Install directory is removed (no files remain)' -Status $dirStatus -Detail $dirDetail

  $leftProcesses = @($State.Processes | Where-Object { $_.ExecutablePath -and $_.ExecutablePath.StartsWith($installPrefix, [System.StringComparison]::OrdinalIgnoreCase) })
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-PROCESSES-REMOVED') -Area 'Process' -Description 'No RenameHub processes remain from the install directory' -Status $(if ($leftProcesses.Count -eq 0) { 'PASS' } else { 'FAIL' }) -Detail ('count=' + $leftProcesses.Count + ' ' + (($leftProcesses | ForEach-Object { $_.Name + '(' + $_.ProcessId + ')' }) -join ', '))

  $hubResidue = $false
  foreach ($listener in @($State.HubListeners)) {
    if ($listener.ExecutablePath -and $listener.ExecutablePath.StartsWith($installPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
      $hubResidue = $true
    }
  }
  $hubStatus = 'PASS'
  $hubDetail = 'listeners=' + (($State.HubListeners | ForEach-Object { $_.LocalAddress + ':' + $_.LocalPort + ' pid=' + $_.ProcessId + ' path=' + $_.ExecutablePath }) -join '; ')
  if ($hubResidue) {
    $hubStatus = 'FAIL'
  } elseif ($State.HubHealth.Ok) {
    $hubStatus = 'INFO'
    $hubDetail = $hubDetail + ' (another Local Hub is still healthy on the port; not from the uninstalled directory)'
  }
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-HUB-PORT-CLEAN') -Area 'Hub' -Description 'No Local Hub from the uninstalled directory listens on the Hub port' -Status $hubStatus -Detail $hubDetail

  $shortcutsLeft = @($State.Shortcuts | Where-Object { $_.Present })
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-SHORTCUTS-REMOVED') -Area 'Shortcuts' -Description 'Desktop and Start Menu shortcuts are removed' -Status $(if ($shortcutsLeft.Count -eq 0) { 'PASS' } else { 'FAIL' }) -Detail (($shortcutsLeft | ForEach-Object { $_.Label + '=' + $_.Path }) -join '; ')

  if ($Baseline) {
    $preservedOk = $true
    $preservedDetail = @()
    $checked = 0
    foreach ($before in @($Baseline.UserData)) {
      if (-not $before.Exists) {
        continue
      }
      $checked++
      $after = @($State.UserData | Where-Object { $_.Label -eq $before.Label })[0]
      $existsNow = ($after -and $after.Exists)
      if (-not $existsNow) {
        $preservedOk = $false
      }
      $preservedDetail += ($before.Label + ' before=' + $before.Exists + ' after=' + [bool]$existsNow)
    }
    if ($checked -eq 0) {
      Add-RhCheck -Checks $Checks -Id ($Prefix + '-USERDATA-PRESERVED') -Area 'Data' -Description 'User data directories are preserved by uninstall' -Status 'SKIP' -Detail 'no user data directory existed before uninstall'
    } else {
      Add-RhCheck -Checks $Checks -Id ($Prefix + '-USERDATA-PRESERVED') -Area 'Data' -Description 'User data directories are preserved by uninstall' -Status $(if ($preservedOk) { 'PASS' } else { 'FAIL' }) -Detail ($preservedDetail -join '; ')
    }
  }
}

function Add-RhUpgradeResidueChecks {
  param(
    [System.Collections.ArrayList]$Checks,
    [object]$Before,
    [object]$After,
    [string]$Prefix,
    [string]$ExpectedVersion = '',
    [string]$ExpectedKind = ''
  )
  $beforeDir = ''
  if ($Before -and $Before.InstallDir) {
    $beforeDir = $Before.InstallDir.TrimEnd('\')
  }
  $afterDir = ''
  if ($After -and $After.InstallDir) {
    $afterDir = $After.InstallDir.TrimEnd('\')
  }
  $entries = @($After.UninstallEntries)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-UNINSTALL-ENTRIES-SINGLE') -Area 'Residue' -Description 'Upgrade leaves exactly one uninstall entry (no cross-kind residue)' -Status $(if ($entries.Count -eq 1) { 'PASS' } else { 'FAIL' }) -Detail ('count=' + $entries.Count + ' entries=' + (($entries | ForEach-Object { $_.KeyName + '(' + $_.DisplayVersion + ')' }) -join ','))
  $hkcuMenu = $After.ContextMenu.HkcuClsidPresent -or (@($After.ContextMenu.Verbs | Where-Object { $_.HkcuPresent }).Count -gt 0)
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-HKCU-MENU-CLEAN') -Area 'Residue' -Description 'Upgrade leaves no duplicate per-user (HKCU) context menu keys' -Status $(if (-not $hkcuMenu) { 'PASS' } else { 'FAIL' }) -Detail ('HKCU CLSID=' + $After.ContextMenu.HkcuClsidPresent)
  $serviceList = @(Get-Service -Name 'RenameHub*' -ErrorAction SilentlyContinue | Where-Object { $null -ne $_ })
  $serviceCount = $serviceList.Count
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-SERVICE-SINGLE') -Area 'Residue' -Description 'Upgrade leaves exactly one RenameHub* service' -Status $(if ($serviceCount -eq 1) { 'PASS' } else { 'FAIL' }) -Detail ('count=' + $serviceCount)
  $oldDirStatus = 'PASS'
  $oldDirDetail = 'before=' + $beforeDir + ' after=' + $afterDir
  if ($beforeDir -and ($beforeDir -ne $afterDir) -and (Test-Path -LiteralPath (Join-Path $beforeDir 'RenameHub.exe') -PathType Leaf)) {
    $oldDirStatus = 'FAIL'
    $oldDirDetail = $oldDirDetail + ' (previous install directory still contains RenameHub.exe)'
  } elseif ($beforeDir -and ($beforeDir -ne $afterDir) -and (Test-Path -LiteralPath $beforeDir -PathType Container)) {
    $oldDirStatus = 'WARN'
    $oldDirDetail = $oldDirDetail + ' (previous install directory still exists)'
  }
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-OLD-DIR') -Area 'Residue' -Description 'No previous install directory residue remains' -Status $oldDirStatus -Detail $oldDirDetail
  $staleProcesses = @()
  if ($beforeDir -and ($beforeDir -ne $afterDir)) {
    $beforePrefix = $beforeDir + '\'
    $staleProcesses = @($After.Processes | Where-Object { $_.ExecutablePath -and $_.ExecutablePath.StartsWith($beforePrefix, [System.StringComparison]::OrdinalIgnoreCase) })
  }
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-STALE-PROCESSES') -Area 'Residue' -Description 'No processes remain from the previous install directory' -Status $(if ($staleProcesses.Count -eq 0) { 'PASS' } else { 'FAIL' }) -Detail ('count=' + $staleProcesses.Count + ' ' + (($staleProcesses | ForEach-Object { $_.Name + '(' + $_.ProcessId + ')' }) -join ', '))
  $foreign = @($After.Processes | Where-Object { $_.ExecutablePath -and (-not $_.ExecutablePath.StartsWith(($afterDir + '\'), [System.StringComparison]::OrdinalIgnoreCase)) })
  Add-RhCheck -Checks $Checks -Id ($Prefix + '-FOREIGN-PROCESSES') -Area 'Residue' -Description 'RenameHub processes running from outside the install directory (for example development builds)' -Status 'INFO' -Detail ('count=' + $foreign.Count + ' ' + (($foreign | ForEach-Object { $_.Name + '(' + $_.ProcessId + ')@' + $_.ExecutablePath }) -join ', '))
}
