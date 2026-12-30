param(
  [string]$Version = "",
  [switch]$SkipStage,
  [switch]$SkipZip
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "dev-common.ps1")

$repoRoot = Get-RepoRoot
if (-not $Version) {
  $Version = (Get-Content -LiteralPath (Join-Path $repoRoot "VERSION") -Raw).Trim()
}
$commit = "unknown"
try {
  $gitCommit = & git -C $repoRoot rev-parse --short HEAD 2>$null
  if ($LASTEXITCODE -eq 0 -and $gitCommit) {
    $commit = $gitCommit.Trim()
  }
} catch {
}
$buildId = if ($commit -eq "unknown") { "$Version-dev" } else { "$Version-$commit" }

$stage = Join-Path $repoRoot "build\stage\win\RenameHub"
$outDir = Join-Path $repoRoot "artifacts\win"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

$makensis = Find-Executable "makensis.exe"
if (-not $makensis) {
  $candidate = "C:\Program Files (x86)\NSIS\makensis.exe"
  if (Test-Path -LiteralPath $candidate -PathType Leaf) {
    $makensis = $candidate
  }
}
if (-not $makensis) {
  throw "makensis.exe was not found. Install NSIS 3.x first."
}
$wix = Find-Executable "wix.exe"
if (-not $wix) {
  $candidate = Join-Path $env:USERPROFILE ".dotnet\tools\wix.exe"
  if (Test-Path -LiteralPath $candidate -PathType Leaf) {
    $wix = $candidate
  }
}
if (-not $wix) {
  throw "wix.exe was not found. Install WiX Toolset 5 first."
}

if (-not $SkipStage) {
  Write-Step "Staging Electron application"
  & (Join-Path $PSScriptRoot "stage-windows-app.ps1") -Version $Version
  if ($LASTEXITCODE -ne 0) {
    throw "Staging failed with exit code $LASTEXITCODE."
  }
}
if (-not (Test-Path -LiteralPath (Join-Path $stage "RenameHub.exe") -PathType Leaf)) {
  throw "Staging output is missing. Run stage-windows-app.ps1 first."
}
$requiredStageFiles = @(
  "RenameHub.exe",
  "rh-service.exe",
  "RenameHubShellExt.dll",
  "scripts\renamehub-service.ps1",
  "resources\app\package.json",
  "resources\hub\rh-hub.exe",
  "resources\hub\web\index.html"
)
$missingStageFiles = @()
foreach ($relative in $requiredStageFiles) {
  if (-not (Test-Path -LiteralPath (Join-Path $stage $relative) -PathType Leaf)) {
    $missingStageFiles += $relative
  }
}
if ($missingStageFiles.Count -gt 0) {
  throw ("Staging output is incomplete; missing: " + ($missingStageFiles -join ", ") + ". Run stage-windows-app.ps1 first.")
}

$icon = Join-Path $repoRoot "apps\desktop\assets\icon.ico"
$installerOut = Join-Path $outDir "RenameHub-$Version-setup.exe"
$portableOut = Join-Path $outDir "RenameHub-$Version-portable.exe"
$msiOut = Join-Path $outDir "RenameHub-$Version.msi"
$zipOut = Join-Path $outDir "RenameHub-$Version-win-x64-portable.zip"

Write-Step "Building NSIS installer"
& $makensis /V2 "/INPUTCHARSET" "UTF8" "/DAPP_VERSION=$Version" "/DAPP_BUILD=$buildId" "/DSTAGE_DIR=$stage" "/DOUT_FILE=$installerOut" "/DAPP_ICON=$icon" (Join-Path $repoRoot "packaging\windows\installer.nsi") | Out-Null
if ($LASTEXITCODE -ne 0) { throw "NSIS installer build failed." }

Write-Step "Building single-file portable"
& $makensis /V2 "/INPUTCHARSET" "UTF8" "/DAPP_VERSION=$Version" "/DAPP_BUILD=$buildId" "/DSTAGE_DIR=$stage" "/DOUT_FILE=$portableOut" "/DAPP_ICON=$icon" (Join-Path $repoRoot "packaging\windows\portable.nsi") | Out-Null
if ($LASTEXITCODE -ne 0) { throw "NSIS portable build failed." }

Write-Step "Preparing MSI stage"
$msiStage = Join-Path $repoRoot "build\msi-stage\RenameHub"
if (Test-Path -LiteralPath $msiStage) {
  $resolvedMsiStage = (Resolve-Path -LiteralPath $msiStage).Path
  $resolvedRepo = (Resolve-Path -LiteralPath $repoRoot).Path
  if (-not $resolvedMsiStage.StartsWith($resolvedRepo, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "Refusing to remove MSI stage outside the repository."
  }
  Remove-Item -LiteralPath $resolvedMsiStage -Recurse -Force
}
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $msiStage) | Out-Null
Copy-Item -LiteralPath $stage -Destination $msiStage -Recurse -Force
$optionalDir = Join-Path $msiStage "optional-dlls"
New-Item -ItemType Directory -Force -Path $optionalDir | Out-Null
foreach ($dll in @("d3dcompiler_47.dll", "vulkan-1.dll")) {
  $sourceDll = Join-Path $msiStage $dll
  if (Test-Path -LiteralPath $sourceDll) {
    Move-Item -LiteralPath $sourceDll -Destination (Join-Path $optionalDir ($dll + ".payload"))
  }
}

Write-Step "Preparing MSI service payload"
$msiServiceDir = Join-Path $repoRoot "build\msi-service"
$resolvedRepo = (Resolve-Path -LiteralPath $repoRoot).Path
if (Test-Path -LiteralPath $msiServiceDir) {
  $resolvedServiceDir = (Resolve-Path -LiteralPath $msiServiceDir).Path
  if (-not $resolvedServiceDir.StartsWith($resolvedRepo, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "Refusing to remove MSI service payload outside the repository."
  }
  Remove-Item -LiteralPath $resolvedServiceDir -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $msiServiceDir | Out-Null
$msiServiceExe = Join-Path $msiStage "rh-service.exe"
if (-not (Test-Path -LiteralPath $msiServiceExe -PathType Leaf)) {
  throw "MSI stage is missing rh-service.exe."
}
Move-Item -LiteralPath $msiServiceExe -Destination (Join-Path $msiServiceDir "rh-service.exe") -Force

Write-Step "Building MSI"
if (Test-Path -LiteralPath $msiOut) { Remove-Item -LiteralPath $msiOut -Force }
& $wix build -arch x64 -d "Version=$Version" -d "StageDir=$msiStage" -d "ServiceDir=$msiServiceDir" -o $msiOut (Join-Path $repoRoot "packaging\windows\renamehub.wxs") | Out-Null
if ($LASTEXITCODE -ne 0) { throw "MSI build failed." }

if (-not $SkipZip) {
  Write-Step "Building ZIP portable"
  if (Test-Path -LiteralPath $zipOut) { Remove-Item -LiteralPath $zipOut -Force }
  Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zipOut -CompressionLevel Optimal -Force
}

Write-Step "Writing checksums"
$files = @($installerOut, $portableOut, $msiOut)
if (-not $SkipZip) { $files += $zipOut }
$lines = @()
foreach ($file in $files) {
  $hash = (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLowerInvariant()
  $lines += ($hash + "  " + (Split-Path -Leaf $file))
}
[IO.File]::WriteAllText((Join-Path $outDir "SHA256SUMS.txt"), (($lines -join "`n") + "`n"), [Text.Encoding]::ASCII)

Write-Host ""
Write-Host "WINDOWS_PACKAGES_OK" -ForegroundColor Green
foreach ($file in $files) {
  Write-Host ("  " + (Split-Path -Leaf $file) + "  " + [math]::Round((Get-Item -LiteralPath $file).Length / 1MB, 1) + " MB")
}
Write-Host ("  Checksums: " + (Join-Path $outDir "SHA256SUMS.txt"))
