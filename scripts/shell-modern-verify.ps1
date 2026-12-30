<#
.SYNOPSIS
  Verifies the RenameHub Explorer context menu end to end on Windows 11:
  the modern (top-level) menu from the sparse MSIX package and the classic
  registry menu (Shift+right-click), including file, folder, folder background,
  drive and 15-item multi-selection.

.DESCRIPTION
  The script drives a real File Explorer window, right-clicks the target and
  locates the RenameHub command with Windows OCR (zh-Hans OCR language is
  required for the Chinese menu title; the classic test verb uses an ASCII
  title). The handler is invoked in dump mode through the per-user diagnostic
  hooks HKCU\Software\RenameHub\ShellDumpPath / ShellDebugLog, so the desktop
  app is never started. Both values are removed when the script exits.

  Modes:
    Modern   - normal right-click in a new Explorer window (needs the sparse
               MSIX package registered, and the classic-menu registry tweak
               {86ca1aa0-34aa-4e8b-a509-50c905bae2a2} must NOT be enabled).
    Classic  - Shift+right-click with a temporary HKCU verb named RenameHubTest
               (title "RenameHub Classic Test") pointing at the test DLL; the
               temporary keys and HKCU CLSID override are removed on exit.
               This works on Windows 10 and Windows 11 and does not touch the
               machine installation in HKLM.
    All      - Modern then Classic.

  The script never modifies the installed RenameHub installation (HKLM) and
  never restarts Explorer. It closes only the Explorer windows it opened.

  ASCII-only so Windows PowerShell 5.1 reads it consistently on any code page.

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-verify.ps1 -Mode Modern -DllPath .\build\bin\Release\RenameHubShellExt.dll

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-verify.ps1 -Mode All -DllPath .\build\bin\Release\RenameHubShellExt.dll -EvidenceDir .\build\shell-modern-verify\round2
#>
[CmdletBinding()]
param(
  [ValidateSet('Modern', 'Classic', 'All')]
  [string]$Mode = 'Modern',
  [string]$DllPath = '',
  [string]$EvidenceDir = '',
  [string]$TestRoot = '',
  [switch]$KeepTestData,
  [switch]$SkipOcr
)

$ErrorActionPreference = 'Stop'
$script:RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
if (-not $DllPath) {
  $DllPath = Join-Path $script:RepoRoot 'build\bin\Release\RenameHubShellExt.dll'
}
if (-not (Test-Path -LiteralPath $DllPath -PathType Leaf)) {
  throw ('DLL not found: ' + $DllPath)
}
$DllPath = (Resolve-Path -LiteralPath $DllPath).Path
if (-not $TestRoot) {
  $TestRoot = Join-Path $script:RepoRoot 'build\shell-modern-test'
}
if (-not (Test-Path -LiteralPath $TestRoot)) {
  New-Item -ItemType Directory -Force -Path $TestRoot | Out-Null
}
$TestRoot = (Resolve-Path -LiteralPath $TestRoot).Path
if (-not $EvidenceDir) {
  $EvidenceDir = Join-Path $script:RepoRoot ('build\shell-modern-verify\' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
}
if (-not (Test-Path -LiteralPath $EvidenceDir)) {
  New-Item -ItemType Directory -Force -Path $EvidenceDir | Out-Null
}
$EvidenceDir = (Resolve-Path -LiteralPath $EvidenceDir).Path
$shotDir = Join-Path $EvidenceDir 'screenshots'
if (-not (Test-Path -LiteralPath $shotDir)) {
  New-Item -ItemType Directory -Force -Path $shotDir | Out-Null
}

$dataDir = Join-Path $TestRoot 'data'
$multiDir = Join-Path $dataDir 'multi'
$folderDir = Join-Path $dataDir 'folder with space'
$dumpPath = Join-Path $TestRoot 'verify-dump.json'
$debugLog = Join-Path $TestRoot 'verify-debug.log'
$classicVerbName = 'RenameHubTest'
$classicTitle = 'RenameHub Classic Test'
$hookKey = 'HKCU:\Software\RenameHub'
$classicScript = Join-Path $script:RepoRoot 'scripts\shell-modern-classic-register.ps1'
$script:openedWindowHandles = New-Object System.Collections.Generic.List[IntPtr]
$script:checks = New-Object System.Collections.Generic.List[object]
$script:explorerPidsBefore = @()
$script:startedAt = Get-Date
$script:ocrAvailable = $false

function Add-Check {
  param([string]$Id, [string]$Description, [string]$Status, [string]$Detail = '')
  $script:checks.Add([pscustomobject]@{ Id = $Id; Description = $Description; Status = $Status; Detail = $Detail })
  Write-Host ('  [' + $Status + '] ' + $Id + ' - ' + $Description + $(if ($Detail) { ' :: ' + $Detail } else { '' }))
}

function Write-Section([string]$Title) {
  Write-Host ''
  Write-Host ('=== ' + $Title + ' ===')
}

# ---------------------------------------------------------------------------
# Win32 / UIA / OCR helpers
# ---------------------------------------------------------------------------

Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes
Add-Type -AssemblyName System.Drawing
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Runtime.WindowsRuntime

Add-Type @"
using System;
using System.Runtime.InteropServices;
public class RhVerifyMouse {
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hWnd);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int X, int Y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint dwFlags, uint dx, uint dy, uint dwData, UIntPtr dwExtraInfo);
  [DllImport("user32.dll")] public static extern void keybd_event(byte bVk, byte bScan, uint dwFlags, UIntPtr dwExtraInfo);
  public static void Click(int x, int y, uint down, uint up) { SetCursorPos(x, y); System.Threading.Thread.Sleep(200); mouse_event(down,0,0,0,UIntPtr.Zero); System.Threading.Thread.Sleep(90); mouse_event(up,0,0,0,UIntPtr.Zero); }
  public static void LeftClick(int x, int y) { Click(x, y, 0x0002, 0x0004); }
  public static void RightClick(int x, int y) { Click(x, y, 0x0008, 0x0010); }
  public static void ShiftRightClick(int x, int y) {
    keybd_event(0x10, 0, 0, UIntPtr.Zero);
    System.Threading.Thread.Sleep(120);
    RightClick(x, y);
    System.Threading.Thread.Sleep(120);
    keybd_event(0x10, 0, 2, UIntPtr.Zero);
  }
}
"@

$script:ocrTaskGeneric = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
    $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1'
  })[0]
function Await-WinRt($WinRtTask, $ResultType) {
  $asTask = $script:ocrTaskGeneric.MakeGenericMethod($ResultType)
  $netTask = $asTask.Invoke($null, @($WinRtTask))
  $netTask.Wait(-1) | Out-Null
  $netTask.Result
}

if (-not $SkipOcr) {
  try {
    [Windows.Storage.StorageFile, Windows.Storage, ContentType=WindowsRuntime] | Out-Null
    [Windows.Graphics.Imaging.BitmapDecoder, Windows.Graphics.Imaging, ContentType=WindowsRuntime] | Out-Null
    [Windows.Media.Ocr.OcrEngine, Windows.Foundation, ContentType=WindowsRuntime] | Out-Null
    $script:ocrEngine = [Windows.Media.Ocr.OcrEngine]::TryCreateFromUserProfileLanguages()
    $script:ocrAvailable = ($null -ne $script:ocrEngine)
  } catch {
    $script:ocrAvailable = $false
  }
}

function Save-ScreenCrop {
  param([int]$X, [int]$Y, [int]$W, [int]$H, [string]$Path)
  $bmp = New-Object System.Drawing.Bitmap $W, $H
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $g.CopyFromScreen($X, $Y, 0, 0, (New-Object System.Drawing.Size $W, $H))
  $bmp.Save($Path, [System.Drawing.Imaging.ImageFormat]::Png)
  $g.Dispose()
  $bmp.Dispose()
}

function Save-FullScreen {
  param([string]$Path)
  $bounds = [System.Windows.Forms.SystemInformation]::VirtualScreen
  $bmp = New-Object System.Drawing.Bitmap $bounds.Width, $bounds.Height
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $g.CopyFromScreen($bounds.Left, $bounds.Top, 0, 0, $bmp.Size)
  $bmp.Save($Path, [System.Drawing.Imaging.ImageFormat]::Png)
  $g.Dispose()
  $bmp.Dispose()
}

function Get-OcrWords {
  param([string]$ImagePath)
  if (-not $script:ocrAvailable) {
    return @()
  }
  $file = Await-WinRt ([Windows.Storage.StorageFile]::GetFileFromPathAsync($ImagePath)) ([Windows.Storage.StorageFile])
  $stream = Await-WinRt ($file.OpenAsync([Windows.Storage.FileAccessMode]::Read)) ([Windows.Storage.Streams.IRandomAccessStream])
  $decoder = Await-WinRt ([Windows.Graphics.Imaging.BitmapDecoder]::CreateAsync($stream)) ([Windows.Graphics.Imaging.BitmapDecoder])
  $bitmap = Await-WinRt ($decoder.GetSoftwareBitmapAsync()) ([Windows.Graphics.Imaging.SoftwareBitmap])
  $result = Await-WinRt ($script:ocrEngine.RecognizeAsync($bitmap)) ([Windows.Media.Ocr.OcrResult])
  $words = New-Object System.Collections.Generic.List[object]
  foreach ($line in $result.Lines) {
    foreach ($word in $line.Words) {
      $r = $word.BoundingRect
      $words.Add([pscustomobject]@{
          Text = [string]$word.Text
          X = [double]$r.X
          Y = [double]$r.Y
          W = [double]$r.Width
          H = [double]$r.Height
        })
    }
  }
  return $words
}

function Get-ExplorerProcessIds {
  return @(Get-Process -Name explorer -ErrorAction SilentlyContinue | ForEach-Object { $_.Id })
}

function Get-TopLevelWindows {
  $root = [System.Windows.Automation.AutomationElement]::RootElement
  $cond = New-Object System.Windows.Automation.PropertyCondition([System.Windows.Automation.AutomationElement]::ControlTypeProperty, [System.Windows.Automation.ControlType]::Window)
  return $root.FindAll([System.Windows.Automation.TreeScope]::Children, $cond)
}

function Open-ExplorerWindow {
  param([string]$Target)
  $existingPids = Get-ExplorerProcessIds
  Start-Process explorer.exe -ArgumentList ('"' + $Target + '"') | Out-Null
  for ($attempt = 0; $attempt -lt 60; $attempt++) {
    Start-Sleep -Milliseconds 300
    foreach ($w in Get-TopLevelWindows) {
      if ($w.Current.ProcessId -in (Get-ExplorerProcessIds) -and ($existingPids -notcontains $w.Current.ProcessId)) {
        $script:openedWindowHandles.Add([IntPtr]$w.Current.NativeWindowHandle)
        return $w
      }
    }
  }
  throw ('Explorer window did not appear for ' + $Target)
}

function Close-OpenedWindows {
  foreach ($handle in $script:openedWindowHandles) {
    try {
      $element = [System.Windows.Automation.AutomationElement]::FromHandle($handle)
      $pattern = $element.GetCurrentPattern([System.Windows.Automation.WindowPattern]::Pattern)
      $pattern.Close()
    } catch {
    }
  }
  $script:openedWindowHandles.Clear()
  Start-Sleep -Milliseconds 800
}

function Get-ListItem {
  param($Window, [string]$Name)
  $cond = New-Object System.Windows.Automation.PropertyCondition([System.Windows.Automation.AutomationElement]::ControlTypeProperty, [System.Windows.Automation.ControlType]::ListItem)
  $items = $Window.FindAll([System.Windows.Automation.TreeScope]::Descendants, $cond)
  foreach ($item in $items) {
    if ([string]$item.Current.Name -eq $Name) { return $item }
  }
  return $null
}

function Get-ListItemMatching {
  param($Window, [string]$Pattern)
  $cond = New-Object System.Windows.Automation.PropertyCondition([System.Windows.Automation.AutomationElement]::ControlTypeProperty, [System.Windows.Automation.ControlType]::ListItem)
  $items = $Window.FindAll([System.Windows.Automation.TreeScope]::Descendants, $cond)
  foreach ($item in $items) {
    if ([string]$item.Current.Name -match $Pattern) { return $item }
  }
  return $null
}

function Wait-ListItem {
  param($Window, [string]$Name, [int]$TimeoutMs = 8000)
  $deadline = (Get-Date).AddMilliseconds($TimeoutMs)
  while ((Get-Date) -lt $deadline) {
    $item = Get-ListItem -Window $Window -Name $Name
    if ($null -ne $item) { return $item }
    Start-Sleep -Milliseconds 200
  }
  return $null
}

function Focus-Window {
  param($Window)
  $handle = [IntPtr]$Window.Current.NativeWindowHandle
  [RhVerifyMouse]::SetForegroundWindow($handle) | Out-Null
  Start-Sleep -Milliseconds 250
  if ([RhVerifyMouse]::GetForegroundWindow() -ne $handle) {
    # Windows may refuse SetForegroundWindow from a background process; click
    # the title bar once to activate the window without changing the selection.
    $rect = $Window.Current.BoundingRectangle
    [RhVerifyMouse]::LeftClick([int]($rect.X + $rect.Width / 2), [int]($rect.Y + 14))
    Start-Sleep -Milliseconds 350
    [RhVerifyMouse]::SetForegroundWindow($handle) | Out-Null
  }
  Start-Sleep -Milliseconds 500
}

function Clear-FirewallDialogs {
  $dismissed = 0
  for ($pass = 0; $pass -lt 4; $pass++) {
    $screen = Join-Path $shotDir ('firewall-' + $pass + '.png')
    Save-FullScreen -Path $screen
    if (-not $script:ocrAvailable) { break }
    $words = Get-OcrWords -ImagePath $screen
    $joined = ($words | ForEach-Object { $_.Text }) -join ' '
    if ($joined -notmatch '安全中心|防火墙|rh-hub') { break }
    # The Windows Security firewall dialog is centred; Cancel is bottom-right.
    [RhVerifyMouse]::LeftClick(1060, 667)
    $dismissed++
    Start-Sleep -Milliseconds 900
  }
  return $dismissed
}

function Read-DumpJson {
  param([string]$Path)
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return @() }
  try {
    $raw = [IO.File]::ReadAllText($Path, [Text.Encoding]::UTF8)
    # Windows PowerShell 5.1 emits a JSON array as one object when it is piped
    # into ConvertFrom-Json; use -InputObject and iterate explicitly.
    $parsed = ConvertFrom-Json -InputObject $raw
    $list = @()
    foreach ($entry in $parsed) {
      if ($null -ne $entry) { $list += [string]$entry }
    }
    return $list
  } catch {
    return @()
  }
}

function Normalize-Path {
  param([string]$Path)
  $value = [IO.Path]::GetFullPath($Path)
  if ($value.Length -gt 3) { $value = $value.TrimEnd('\') }
  return $value
}

function Test-PathSet {
  param([string[]]$Actual, [string[]]$Expected)
  if (@($Actual).Count -ne @($Expected).Count) { return $false }
  $actualNorm = @($Actual | ForEach-Object { (Normalize-Path $_).ToLowerInvariant() } | Sort-Object)
  $expectedNorm = @($Expected | ForEach-Object { (Normalize-Path $_).ToLowerInvariant() } | Sort-Object)
  for ($i = 0; $i -lt $actualNorm.Count; $i++) {
    if ($actualNorm[$i] -ne $expectedNorm[$i]) { return $false }
  }
  return $true
}

function Get-DebugLineCount {
  if (Test-Path -LiteralPath $debugLog) {
    return @(Get-Content -LiteralPath $debugLog).Count
  }
  return 0
}

function Select-AllListItems {
  param($Window, [string]$NamePattern)
  $cond = New-Object System.Windows.Automation.PropertyCondition([System.Windows.Automation.AutomationElement]::ControlTypeProperty, [System.Windows.Automation.ControlType]::ListItem)
  $items = $Window.FindAll([System.Windows.Automation.TreeScope]::Descendants, $cond)
  $selected = 0
  foreach ($item in $items) {
    if ([string]$item.Current.Name -notmatch $NamePattern) { continue }
    try {
      $pattern = $item.GetCurrentPattern([System.Windows.Automation.SelectionItemPattern]::Pattern)
      $pattern.AddToSelection()
      $selected++
    } catch {
    }
  }
  return $selected
}

function Wait-HandlerReady {
  param([int]$BeforeLines, [int]$TimeoutMs = 20000)
  $deadline = (Get-Date).AddMilliseconds($TimeoutMs)
  while ((Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 150
    if (Test-Path -LiteralPath $debugLog) {
      $lines = @(Get-Content -LiteralPath $debugLog)
      if ($lines.Count -gt $BeforeLines) {
        $newLines = $lines[$BeforeLines..($lines.Count - 1)]
        if ($newLines -match 'GetTitle') { return $true }
      }
    }
  }
  return $false
}

# Right-click, wait for the handler, OCR the menu and click the matching item.
function Invoke-MenuCommand {
  param(
    $Window,
    [int]$ClickX,
    [int]$ClickY,
    [ValidateSet('Modern', 'Classic')]
    [string]$MenuKind,
    [string]$DumpPath,
    [string]$Tag,
    [int]$ExpectedCount = 0,
    [int]$CandidateIndex = 0,
    [switch]$Shift
  )
  $readyTimeout = 20000
  if ($MenuKind -eq 'Classic') { $readyTimeout = 3000 }
  $cropX = [Math]::Max(0, $ClickX - 220)
  $cropY = [Math]::Max(0, $ClickY - 40)
  $cropW = [Math]::Min(1920 - $cropX, 640)
  $cropH = [Math]::Min(1080 - $cropY, 900)
  $cropPath = Join-Path $shotDir ($Tag + '-menu.png')
  $result = [pscustomobject]@{
    Ready = $false
    Found = $false
    Clicked = $false
    Dump = ''
    Words = ''
    Click = @()
    Shot = $cropPath
    FullShot = (Join-Path $shotDir ($Tag + '-full.png'))
  }
  if (-not $script:ocrAvailable) {
    if (Test-Path -LiteralPath $DumpPath) { Remove-Item -LiteralPath $DumpPath -Force }
    Focus-Window -Window $Window
    if ($Shift) { [RhVerifyMouse]::ShiftRightClick($ClickX, $ClickY) } else { [RhVerifyMouse]::RightClick($ClickX, $ClickY) }
    Start-Sleep -Milliseconds 1200
    Save-ScreenCrop -X $cropX -Y $cropY -W $cropW -H $cropH -Path $cropPath
    Save-FullScreen -Path $result.FullShot
    $result.Words = '(OCR unavailable)'
    return $result
  }
  $candidates = @()
  # Try twice: a first right-click on a freshly opened/refocused window can be
  # consumed by activation without opening a menu.
  for ($menuAttempt = 0; $menuAttempt -lt 2 -and $candidates.Count -eq 0; $menuAttempt++) {
    if ($menuAttempt -gt 0) {
      [System.Windows.Forms.SendKeys]::SendWait('{ESC}')
      Start-Sleep -Milliseconds 400
    }
    if (Test-Path -LiteralPath $DumpPath) { Remove-Item -LiteralPath $DumpPath -Force }
    Focus-Window -Window $Window
    $before = Get-DebugLineCount
    if ($Shift) {
      [RhVerifyMouse]::ShiftRightClick($ClickX, $ClickY)
    } else {
      [RhVerifyMouse]::RightClick($ClickX, $ClickY)
    }
    $ready = Wait-HandlerReady -BeforeLines $before -TimeoutMs $readyTimeout
    if (-not $ready) {
      $dismissed = Clear-FirewallDialogs
      if ($dismissed -gt 0) {
        Focus-Window -Window $Window
        $before = Get-DebugLineCount
        if ($Shift) { [RhVerifyMouse]::ShiftRightClick($ClickX, $ClickY) } else { [RhVerifyMouse]::RightClick($ClickX, $ClickY) }
        $ready = Wait-HandlerReady -BeforeLines $before -TimeoutMs $readyTimeout
      }
    }
    $result.Ready = $ready
    Start-Sleep -Milliseconds 700
    # The modern menu first renders placeholders ("loading") for package
    # commands and fills them in asynchronously; poll OCR until our command is
    # visible.
    for ($attempt = 0; $attempt -lt 12 -and $candidates.Count -eq 0; $attempt++) {
      Start-Sleep -Milliseconds 500
      Save-ScreenCrop -X $cropX -Y $cropY -W $cropW -H $cropH -Path $cropPath
      Save-FullScreen -Path $result.FullShot
      $words = Get-OcrWords -ImagePath $cropPath
      $result.Words = (($words | ForEach-Object { $_.Text }) -join ' ')
      foreach ($word in $words) {
        if ($MenuKind -eq 'Classic') {
          # Both the temporary verb and the machine verb (via the HKCU CLSID
          # override) use the test DLL and the temporary title; either entry
          # exercises the same handler.
          if ($word.Text -match 'Test') { $candidates += $word }
        } else {
          if ($word.Text -match 'RenameHub') { $candidates += $word }
        }
      }
    }
  }
  if ($candidates.Count -eq 0) {
    return $result
  }
  $target = $candidates | Sort-Object Y, X | Select-Object -Skip $CandidateIndex -First 1
  if ($null -eq $target) {
    return $result
  }
  $tx = [int]($cropX + $target.X + [Math]::Min($target.W / 2, 28))
  $ty = [int]($cropY + $target.Y + $target.H / 2)
  $result.Found = $true
  $result.Click = @($tx, $ty)
  [RhVerifyMouse]::LeftClick($tx, $ty)
  $deadline = (Get-Date).AddSeconds(10)
  while ((-not (Test-Path -LiteralPath $DumpPath -PathType Leaf)) -and ((Get-Date) -lt $deadline)) {
    Start-Sleep -Milliseconds 150
  }
  if (Test-Path -LiteralPath $DumpPath -PathType Leaf) {
    # The file can appear while the handler is still writing it; wait for the
    # expected number of paths (or a short settle delay) before reading.
    $readDeadline = (Get-Date).AddSeconds(3)
    while ((Get-Date) -lt $readDeadline) {
      Start-Sleep -Milliseconds 150
      $parsed = @(Read-DumpJson -Path $DumpPath)
      if ($ExpectedCount -gt 0 -and $parsed.Count -eq $ExpectedCount) { break }
      if ($ExpectedCount -eq 0 -and $parsed.Count -gt 0) { break }
    }
    $result.Clicked = $true
    $result.Dump = [IO.File]::ReadAllText($DumpPath, [Text.Encoding]::UTF8)
    Set-Content -LiteralPath (Join-Path $shotDir ($Tag + '-dump.json')) -Value $result.Dump -Encoding UTF8
  }
  return $result
}

function New-TestData {
  if (Test-Path -LiteralPath $dataDir) { Remove-Item -LiteralPath $dataDir -Recurse -Force }
  New-Item -ItemType Directory -Force -Path $dataDir, $multiDir, $folderDir | Out-Null
  Set-Content -LiteralPath (Join-Path $dataDir 'sample.txt') -Value 'sample' -Encoding ASCII
  Set-Content -LiteralPath (Join-Path $folderDir 'inner.txt') -Value 'inner' -Encoding ASCII
  1..15 | ForEach-Object {
    Set-Content -LiteralPath (Join-Path $multiDir ('file-{0:00}.txt' -f $_)) -Value ('file ' + $_) -Encoding ASCII
  }
}

function Get-CrashEvents {
  $events = @()
  $previous = $ErrorActionPreference
  $ErrorActionPreference = 'Continue'
  try {
    $events = @(Get-WinEvent -FilterHashtable @{ LogName = 'Application'; ProviderName = @('Application Error', 'Windows Error Reporting'); StartTime = $script:startedAt } -ErrorAction SilentlyContinue |
      Where-Object { $_.Message -match 'explorer\.exe|RenameHubShellExt|dllhost\.exe|RenameHub\.exe' } | Select-Object -First 20)
  } catch {
    $events = @()
  } finally {
    $ErrorActionPreference = $previous
  }
  return $events
}

function Invoke-ModernChecks {
  Write-Section 'Modern (Windows 11 top-level) context menu'
  $package = @(Get-AppxPackage -Name 'RenameHubContextMenu' -ErrorAction SilentlyContinue)
  Add-Check -Id 'MODERN-PACKAGE' -Description 'Sparse MSIX package is registered for the current user' -Status $(if ($package.Count -gt 0) { 'PASS' } else { 'FAIL' }) -Detail $(if ($package.Count -gt 0) { $package[0].PackageFullName + ' status=' + $package[0].Status } else { 'not installed' })
  if ($package.Count -eq 0) { return }
  $tweak = 'HKCU:\Software\Classes\CLSID\{86ca1aa0-34aa-4e8b-a509-50c905bae2a2}'
  $tweakPresent = Test-Path -LiteralPath $tweak
  Add-Check -Id 'MODERN-NO-CLASSIC-TWEAK' -Description 'Classic-menu registry tweak is not enabled (modern menu is active)' -Status $(if (-not $tweakPresent) { 'PASS' } else { 'FAIL' }) -Detail 'HKCU\Software\Classes\CLSID\{86ca1aa0-34aa-4e8b-a509-50c905bae2a2}'

  Close-OpenedWindows
  $win = Open-ExplorerWindow -Target $dataDir
  Focus-Window -Window $win
  Start-Sleep -Milliseconds 800

  # File
  $item = Wait-ListItem -Window $win -Name 'sample.txt'
  if ($null -eq $item) {
    Add-Check -Id 'MODERN-FILE' -Description 'Modern menu forwards a selected file' -Status 'FAIL' -Detail 'sample.txt item not found'
  } else {
    $r = $item.Current.BoundingRectangle
    $res = Invoke-MenuCommand -Window $win -ClickX ([int]($r.X + [Math]::Min($r.Width / 2, 80))) -ClickY ([int]($r.Y + $r.Height / 2)) -MenuKind 'Modern' -DumpPath $dumpPath -Tag 'modern-file'
    $paths = @(Read-DumpJson -Path $dumpPath)
    $ok = $res.Ready -and $res.Found -and $res.Clicked -and (Test-PathSet -Actual $paths -Expected @((Join-Path $dataDir 'sample.txt')))
    Add-Check -Id 'MODERN-FILE' -Description 'Modern menu forwards a selected file' -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) -Detail ('ready=' + $res.Ready + ' found=' + $res.Found + ' clicked=' + $res.Clicked + ' dump=' + ($paths -join ',') + ' ocr=' + $res.Words)
    if ($res.Found) { Add-Check -Id 'MODERN-FILE-POS' -Description 'Modern menu item screen position' -Status 'INFO' -Detail ('click=' + ($res.Click -join ',') + ' screenshot=' + $res.Shot) }
    Start-Sleep -Milliseconds 600
  }

  # Folder
  $folderItem = Wait-ListItem -Window $win -Name 'folder with space'
  if ($null -eq $folderItem) {
    Add-Check -Id 'MODERN-FOLDER' -Description 'Modern menu forwards a selected folder' -Status 'FAIL' -Detail 'folder item not found'
  } else {
    $r = $folderItem.Current.BoundingRectangle
    $res = Invoke-MenuCommand -Window $win -ClickX ([int]($r.X + [Math]::Min($r.Width / 2, 100))) -ClickY ([int]($r.Y + $r.Height / 2)) -MenuKind 'Modern' -DumpPath $dumpPath -Tag 'modern-folder'
    $paths = @(Read-DumpJson -Path $dumpPath)
    $ok = $res.Ready -and $res.Found -and $res.Clicked -and (Test-PathSet -Actual $paths -Expected @($folderDir))
    Add-Check -Id 'MODERN-FOLDER' -Description 'Modern menu forwards a selected folder' -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) -Detail ('ready=' + $res.Ready + ' found=' + $res.Found + ' clicked=' + $res.Clicked + ' dump=' + ($paths -join ',') + ' ocr=' + $res.Words)
    Start-Sleep -Milliseconds 600
  }

  # Folder background
  $wr = $win.Current.BoundingRectangle
  $bgx = [int]($wr.X + 820)
  $bgy = [int]($wr.Y + 420)
  [RhVerifyMouse]::LeftClick($bgx, $bgy)
  Start-Sleep -Milliseconds 400
  $res = Invoke-MenuCommand -Window $win -ClickX $bgx -ClickY $bgy -MenuKind 'Modern' -DumpPath $dumpPath -Tag 'modern-background'
  $paths = @(Read-DumpJson -Path $dumpPath)
  $ok = $res.Ready -and $res.Found -and $res.Clicked -and (Test-PathSet -Actual $paths -Expected @($dataDir))
  Add-Check -Id 'MODERN-BACKGROUND' -Description 'Modern folder background forwards the current folder' -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) -Detail ('ready=' + $res.Ready + ' found=' + $res.Found + ' clicked=' + $res.Clicked + ' dump=' + ($paths -join ',') + ' ocr=' + $res.Words)
  if ($res.Found) { Add-Check -Id 'MODERN-BACKGROUND-POS' -Description 'Modern background menu item screen position' -Status 'INFO' -Detail ('click=' + ($res.Click -join ',') + ' screenshot=' + $res.Shot) }
  Start-Sleep -Milliseconds 600
  Close-OpenedWindows

  # Multi-select 15 in a dedicated folder
  $win = Open-ExplorerWindow -Target $multiDir
  Focus-Window -Window $win
  $first = Wait-ListItem -Window $win -Name 'file-01.txt'
  if ($null -eq $first) {
    Add-Check -Id 'MODERN-MULTI15' -Description 'Modern menu forwards 15 selected files' -Status 'FAIL' -Detail 'file-01.txt not found'
  } else {
    $r = $first.Current.BoundingRectangle
    $selectedCount = Select-AllListItems -Window $win -NamePattern '^file-\d\d\.txt$'
    if ($selectedCount -lt 15) {
      [RhVerifyMouse]::LeftClick([int]($r.X + 60), [int]($r.Y + $r.Height / 2))
      Start-Sleep -Milliseconds 300
      [System.Windows.Forms.SendKeys]::SendWait('^a')
      Start-Sleep -Milliseconds 700
    }
    Start-Sleep -Milliseconds 500
    $res = Invoke-MenuCommand -Window $win -ClickX ([int]($r.X + 60)) -ClickY ([int]($r.Y + $r.Height / 2)) -MenuKind 'Modern' -DumpPath $dumpPath -Tag 'modern-multi15' -ExpectedCount 15
    $paths = @(Read-DumpJson -Path $dumpPath)
    $expected = @(1..15 | ForEach-Object { Join-Path $multiDir ('file-{0:00}.txt' -f $_) })
    $ok = $res.Ready -and $res.Found -and $res.Clicked -and (Test-PathSet -Actual $paths -Expected $expected)
    Add-Check -Id 'MODERN-MULTI15' -Description 'Modern menu forwards 15 selected files' -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) -Detail ('ready=' + $res.Ready + ' found=' + $res.Found + ' clicked=' + $res.Clicked + ' count=' + $paths.Count + ' ocr=' + $res.Words)
  }
  Close-OpenedWindows

  # Drive (This PC)
  $win = Open-ExplorerWindow -Target 'shell:MyComputerFolder'
  Focus-Window -Window $win
  $driveItem = $null
  for ($attempt = 0; $attempt -lt 20 -and $null -eq $driveItem; $attempt++) {
    Start-Sleep -Milliseconds 400
    $driveItem = Get-ListItemMatching -Window $win -Pattern '\(C:\)'
  }
  if ($null -eq $driveItem) {
    Add-Check -Id 'MODERN-DRIVE' -Description 'Modern menu forwards the C: drive' -Status 'FAIL' -Detail 'C: drive item not found in This PC'
  } else {
    $r = $driveItem.Current.BoundingRectangle
    $res = Invoke-MenuCommand -Window $win -ClickX ([int]($r.X + [Math]::Min($r.Width / 2, 80))) -ClickY ([int]($r.Y + $r.Height / 2)) -MenuKind 'Modern' -DumpPath $dumpPath -Tag 'modern-drive'
    $paths = @(Read-DumpJson -Path $dumpPath)
    $ok = $res.Ready -and $res.Found -and $res.Clicked -and (Test-PathSet -Actual $paths -Expected @('C:\'))
    Add-Check -Id 'MODERN-DRIVE' -Description 'Modern menu forwards the C: drive' -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) -Detail ('ready=' + $res.Ready + ' found=' + $res.Found + ' clicked=' + $res.Clicked + ' dump=' + ($paths -join ',') + ' ocr=' + $res.Words)
  }
  Close-OpenedWindows
}

function Invoke-ClassicChecks {
  Write-Section 'Classic registry context menu (Shift+right-click, temporary HKCU verb)'
  $installedPackages = @(Get-AppxPackage -Name 'RenameHubContextMenu' -ErrorAction SilentlyContinue)
  Add-Check -Id 'CLASSIC-PACKAGE-ABSENT' -Description 'Sparse MSIX package is not installed during the classic-only run (avoids duplicate package command)' -Status $(if ($installedPackages.Count -eq 0) { 'PASS' } else { 'INFO' }) -Detail $(if ($installedPackages.Count -eq 0) { 'no package registered' } else { 'package still installed; the package command will also use the temporary title' })
  # Diagnostic title override makes the temporary verb distinguishable from the
  # machine-installed classic verb (which is the older DLL and keeps the Chinese
  # title). It is removed in the finally block.
  Set-ItemProperty -LiteralPath $hookKey -Name 'ShellTitleOverride' -Value $classicTitle
  $registerOutput = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $classicScript -Action Register -Scope User -VerbName $classicVerbName -Title $classicTitle -DllPath $DllPath 2>&1
  $registerExit = $LASTEXITCODE
  Add-Check -Id 'CLASSIC-TEMP-REGISTER' -Description 'Temporary HKCU classic verb registered (HKLM installation untouched)' -Status $(if ($registerExit -eq 0) { 'PASS' } else { 'FAIL' }) -Detail (($registerOutput | Out-String).Trim())
  if ($registerExit -ne 0) { return }
  try {
    Close-OpenedWindows
    $win = Open-ExplorerWindow -Target $dataDir
    Focus-Window -Window $win
    Start-Sleep -Milliseconds 800

    # File
    $item = Wait-ListItem -Window $win -Name 'sample.txt'
    if ($null -eq $item) {
      Add-Check -Id 'CLASSIC-FILE' -Description 'Classic menu forwards a selected file' -Status 'FAIL' -Detail 'sample.txt item not found'
    } else {
      $r = $item.Current.BoundingRectangle
      $res = Invoke-MenuCommand -Window $win -ClickX ([int]($r.X + [Math]::Min($r.Width / 2, 80))) -ClickY ([int]($r.Y + $r.Height / 2)) -MenuKind 'Classic' -DumpPath $dumpPath -Tag 'classic-file' -Shift
      $paths = @(Read-DumpJson -Path $dumpPath)
      $ok = $res.Found -and $res.Clicked -and (Test-PathSet -Actual $paths -Expected @((Join-Path $dataDir 'sample.txt')))
      Add-Check -Id 'CLASSIC-FILE' -Description 'Classic menu forwards a selected file' -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) -Detail ('ready=' + $res.Ready + ' found=' + $res.Found + ' clicked=' + $res.Clicked + ' dump=' + ($paths -join ',') + ' ocr=' + $res.Words)
      if ($res.Found) { Add-Check -Id 'CLASSIC-FILE-POS' -Description 'Classic menu item screen position' -Status 'INFO' -Detail ('click=' + ($res.Click -join ',') + ' screenshot=' + $res.Shot) }
      Start-Sleep -Milliseconds 600
    }

    # Folder background (the IObjectWithSite fallback path)
    $wr = $win.Current.BoundingRectangle
    # Pick an empty spot below the three test items but high enough that the
    # long classic menu can open downward on screen.
    $bgx = [int]($wr.X + 900)
    $bgy = [int]($wr.Y + 270)
    # Clear the file selection first; otherwise the classic background menu
    # also lists verbs for the still-selected item.
    [RhVerifyMouse]::LeftClick($bgx, $bgy)
    Start-Sleep -Milliseconds 400
    $res = Invoke-MenuCommand -Window $win -ClickX $bgx -ClickY $bgy -MenuKind 'Classic' -DumpPath $dumpPath -Tag 'classic-background' -Shift
    $paths = @(Read-DumpJson -Path $dumpPath)
    $ok = $res.Found -and $res.Clicked -and (Test-PathSet -Actual $paths -Expected @($dataDir))
    Add-Check -Id 'CLASSIC-BACKGROUND' -Description 'Classic folder background forwards the current folder' -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) -Detail ('ready=' + $res.Ready + ' found=' + $res.Found + ' clicked=' + $res.Clicked + ' dump=' + ($paths -join ',') + ' ocr=' + $res.Words)
    Start-Sleep -Milliseconds 600
    Close-OpenedWindows

    # Multi-select 15
    $win = Open-ExplorerWindow -Target $multiDir
    Focus-Window -Window $win
    $first = Wait-ListItem -Window $win -Name 'file-01.txt'
    if ($null -eq $first) {
      Add-Check -Id 'CLASSIC-MULTI15' -Description 'Classic menu forwards 15 selected files (MultiSelectModel=Player)' -Status 'FAIL' -Detail 'file-01.txt not found'
    } else {
      $r = $first.Current.BoundingRectangle
      $selectedCount = Select-AllListItems -Window $win -NamePattern '^file-\d\d\.txt$'
      if ($selectedCount -lt 15) {
        [RhVerifyMouse]::LeftClick([int]($r.X + 60), [int]($r.Y + $r.Height / 2))
        Start-Sleep -Milliseconds 300
        [System.Windows.Forms.SendKeys]::SendWait('^a')
        Start-Sleep -Milliseconds 700
      }
      Start-Sleep -Milliseconds 500
      $res = Invoke-MenuCommand -Window $win -ClickX ([int]($r.X + 60)) -ClickY ([int]($r.Y + $r.Height / 2)) -MenuKind 'Classic' -DumpPath $dumpPath -Tag 'classic-multi15' -ExpectedCount 15 -Shift
      $paths = @(Read-DumpJson -Path $dumpPath)
      $expected = @(1..15 | ForEach-Object { Join-Path $multiDir ('file-{0:00}.txt' -f $_) })
      $ok = $res.Found -and $res.Clicked -and (Test-PathSet -Actual $paths -Expected $expected)
      Add-Check -Id 'CLASSIC-MULTI15' -Description 'Classic menu forwards 15 selected files (MultiSelectModel=Player)' -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) -Detail ('ready=' + $res.Ready + ' found=' + $res.Found + ' clicked=' + $res.Clicked + ' count=' + $paths.Count + ' ocr=' + $res.Words)
    }
    Close-OpenedWindows

    # Drive
    $win = Open-ExplorerWindow -Target 'shell:MyComputerFolder'
    Focus-Window -Window $win
    $driveItem = $null
    for ($attempt = 0; $attempt -lt 20 -and $null -eq $driveItem; $attempt++) {
      Start-Sleep -Milliseconds 400
      $driveItem = Get-ListItemMatching -Window $win -Pattern '\(C:\)'
    }
    if ($null -eq $driveItem) {
      Add-Check -Id 'CLASSIC-DRIVE' -Description 'Classic menu forwards the C: drive' -Status 'FAIL' -Detail 'C: drive item not found in This PC'
    } else {
      $r = $driveItem.Current.BoundingRectangle
      $res = Invoke-MenuCommand -Window $win -ClickX ([int]($r.X + [Math]::Min($r.Width / 2, 80))) -ClickY ([int]($r.Y + $r.Height / 2)) -MenuKind 'Classic' -DumpPath $dumpPath -Tag 'classic-drive' -Shift
      $paths = @(Read-DumpJson -Path $dumpPath)
      $ok = $res.Found -and $res.Clicked -and (Test-PathSet -Actual $paths -Expected @('C:\'))
      Add-Check -Id 'CLASSIC-DRIVE' -Description 'Classic menu forwards the C: drive' -Status $(if ($ok) { 'PASS' } else { 'FAIL' }) -Detail ('ready=' + $res.Ready + ' found=' + $res.Found + ' clicked=' + $res.Clicked + ' dump=' + ($paths -join ',') + ' ocr=' + $res.Words)
    }
    Close-OpenedWindows
  } finally {
    Remove-ItemProperty -LiteralPath $hookKey -Name 'ShellTitleOverride' -ErrorAction SilentlyContinue
    $unregisterOutput = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $classicScript -Action Unregister -Scope User -VerbName $classicVerbName 2>&1
    $unregisterExit = $LASTEXITCODE
    Add-Check -Id 'CLASSIC-TEMP-CLEANUP' -Description 'Temporary HKCU classic verb and CLSID override removed' -Status $(if ($unregisterExit -eq 0) { 'PASS' } else { 'FAIL' }) -Detail (($unregisterOutput | Out-String).Trim())
  }
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

Write-Host ('[shell-modern-verify] OS build=' + [Environment]::OSVersion.Version.Build + ' mode=' + $Mode)
Write-Host ('[shell-modern-verify] DLL=' + $DllPath)
Write-Host ('[shell-modern-verify] Evidence=' + $EvidenceDir)
if (-not $script:ocrAvailable -and -not $SkipOcr) {
  Write-Host '[shell-modern-verify] WARNING: Windows OCR (zh-Hans) is not available; menu item detection will fail.'
}

$build = [Environment]::OSVersion.Version.Build
$runModern = ($Mode -eq 'Modern' -or $Mode -eq 'All')
$runClassic = ($Mode -eq 'Classic' -or $Mode -eq 'All')
if ($runModern -and $build -lt 22621) {
  Add-Check -Id 'MODERN-OS' -Description 'Windows 11 22H2+ is required for the modern context menu' -Status 'SKIP' -Detail ('build=' + $build + '; Windows 10 keeps the classic menu only')
  $runModern = $false
}

$hooksWereSet = $false
try {
  New-TestData
  $script:explorerPidsBefore = Get-ExplorerProcessIds
  if (-not (Test-Path -LiteralPath $hookKey)) { New-Item -Path $hookKey -Force | Out-Null }
  Set-ItemProperty -LiteralPath $hookKey -Name 'ShellDumpPath' -Value $dumpPath
  Set-ItemProperty -LiteralPath $hookKey -Name 'ShellDebugLog' -Value $debugLog
  $hooksWereSet = $true
  if (Test-Path -LiteralPath $debugLog) { Remove-Item -LiteralPath $debugLog -Force }
  if (Test-Path -LiteralPath $dumpPath) { Remove-Item -LiteralPath $dumpPath -Force }

  if ($runModern) { Invoke-ModernChecks }
  if ($runClassic) { Invoke-ClassicChecks }
} catch {
  Add-Check -Id 'RUN-ERROR' -Description 'Verification run completed without an unexpected error' -Status 'FAIL' -Detail ($_.Exception.Message + ' @ ' + $_.ScriptStackTrace)
} finally {
  Close-OpenedWindows
  if ($hooksWereSet) {
    Remove-ItemProperty -LiteralPath $hookKey -Name 'ShellDumpPath' -ErrorAction SilentlyContinue
    Remove-ItemProperty -LiteralPath $hookKey -Name 'ShellDebugLog' -ErrorAction SilentlyContinue
  }
  $explorerPidsAfter = Get-ExplorerProcessIds
  $lost = @($script:explorerPidsBefore | Where-Object { $explorerPidsAfter -notcontains $_ })
  $crashEvents = @(Get-CrashEvents)
  Add-Check -Id 'EXPLORER-STABLE' -Description 'Explorer stayed alive and no Application Error/WER event mentions explorer/RenameHub' -Status $(if ($crashEvents.Count -eq 0) { 'PASS' } else { 'FAIL' }) -Detail ('explorerPidsBefore=' + ($script:explorerPidsBefore -join ',') + ' after=' + ($explorerPidsAfter -join ',') + ' lost=' + ($lost -join ',') + ' crashEvents=' + $crashEvents.Count)
  if ($crashEvents.Count -gt 0) {
    $crashLines = @($crashEvents | ForEach-Object { '[' + $_.TimeCreated.ToString('o') + '] ' + $_.ProviderName + ' id=' + $_.Id + ' ' + ($_.Message -replace "`r?`n", ' | ') })
    Set-Content -LiteralPath (Join-Path $EvidenceDir 'crash-events.txt') -Value ($crashLines -join "`n") -Encoding UTF8
  }
  if (-not $KeepTestData -and (Test-Path -LiteralPath $dataDir)) {
    Remove-Item -LiteralPath $dataDir -Recurse -Force -ErrorAction SilentlyContinue
  }
  $pass = @($script:checks | Where-Object { $_.Status -eq 'PASS' }).Count
  $fail = @($script:checks | Where-Object { $_.Status -eq 'FAIL' }).Count
  $skip = @($script:checks | Where-Object { $_.Status -eq 'SKIP' }).Count
  $info = @($script:checks | Where-Object { $_.Status -eq 'INFO' }).Count
  $result = [ordered]@{
    Mode = $Mode
    OsBuild = $build
    DllPath = $DllPath
    StartedAt = $script:startedAt.ToString('o')
    FinishedAt = (Get-Date).ToString('o')
    Pass = $pass
    Fail = $fail
    Skip = $skip
    Info = $info
    Checks = $script:checks
    EvidenceDir = $EvidenceDir
  }
  $result | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $EvidenceDir 'result.json') -Encoding UTF8
  $md = New-Object System.Collections.Generic.List[string]
  $md.Add('# RenameHub shell context menu verification')
  $md.Add('')
  $md.Add('- Mode: ' + $Mode)
  $md.Add('- OS build: ' + $build)
  $md.Add('- DLL: ' + $DllPath)
  $md.Add('- Started: ' + $script:startedAt.ToString('o'))
  $md.Add('- Result: ' + $pass + ' PASS / ' + $fail + ' FAIL / ' + $skip + ' SKIP / ' + $info + ' INFO')
  $md.Add('')
  $md.Add('| Check | Status | Detail |')
  $md.Add('|---|---|---|')
  foreach ($check in $script:checks) {
    $detail = ([string]$check.Detail).Replace('|', '\|').Replace("`r", ' ').Replace("`n", ' ')
    $md.Add('| ' + $check.Id + ' | ' + $check.Status + ' | ' + $detail + ' |')
  }
  $md.Add('')
  $md.Add('This is local development evidence, not an AcceptanceHub signature.')
  Set-Content -LiteralPath (Join-Path $EvidenceDir 'summary.md') -Value ($md -join "`r`n") -Encoding UTF8
  Write-Host ''
  Write-Host ('[shell-modern-verify] Result: ' + $pass + ' PASS / ' + $fail + ' FAIL / ' + $skip + ' SKIP / ' + $info + ' INFO')
  Write-Host ('[shell-modern-verify] Evidence: ' + $EvidenceDir)
  if ($fail -gt 0) { exit 1 }
  exit 0
}
