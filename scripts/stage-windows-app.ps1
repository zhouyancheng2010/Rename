param(
  [string]$Version = "",
  [string]$OutputDir = ""
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "dev-common.ps1")

$repoRoot = Get-RepoRoot
if (-not $Version) {
  $Version = (Get-Content -LiteralPath (Join-Path $repoRoot "VERSION") -Raw).Trim()
}
$buildRoot = Join-Path $repoRoot "build"
$cppReleaseDir = Join-Path $buildRoot "bin\Release"
$hubExe = Join-Path $cppReleaseDir "rh-hub.exe"
$serviceExe = Join-Path $cppReleaseDir "rh-service.exe"
$shellExtDll = Join-Path $cppReleaseDir "RenameHubShellExt.dll"
$shellExtIcon = Join-Path $repoRoot "engine\shell\RenameHubShellExt.ico"
$webRoot = Join-Path $buildRoot "web"
$desktopDir = Join-Path $repoRoot "apps\desktop"
$electronDist = Join-Path $desktopDir "node_modules\electron\dist"
$electronExe = Join-Path $electronDist "electron.exe"
$serviceHelper = Join-Path $repoRoot "packaging\windows\renamehub-service.ps1"
if (-not $OutputDir) {
  $OutputDir = Join-Path $buildRoot "stage\win\RenameHub"
}

$buildArtifacts = @($hubExe, $serviceExe, $shellExtDll, (Join-Path $webRoot "index.html"), $electronExe)
$missing = $false
foreach ($required in $buildArtifacts) {
  if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
    $missing = $true
  }
}
if ($missing) {
  Write-Step "Build artifacts are missing; running Build All"
  & (Join-Path $PSScriptRoot "build-all.ps1")
}
foreach ($required in ($buildArtifacts + @($serviceHelper))) {
  if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
    throw "Required artifact is missing after build: $required"
  }
}

$resolvedRepo = (Resolve-Path -LiteralPath $repoRoot).Path
$stageParent = Split-Path -Parent $OutputDir
New-Item -ItemType Directory -Force -Path $stageParent | Out-Null
$resolvedStageParent = (Resolve-Path -LiteralPath $stageParent).Path
$resolvedOutput = Join-Path $resolvedStageParent (Split-Path -Leaf $OutputDir)
if (-not $resolvedOutput.StartsWith($resolvedRepo, [System.StringComparison]::OrdinalIgnoreCase)) {
  throw "Refusing to write staging output outside the repository: $resolvedOutput"
}
if (Test-Path -LiteralPath $resolvedOutput) {
  Remove-Item -LiteralPath $resolvedOutput -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $resolvedOutput | Out-Null

Write-Step "Copying Electron runtime"
Get-ChildItem -LiteralPath $electronDist -Force | ForEach-Object {
  Copy-Item -LiteralPath $_.FullName -Destination $resolvedOutput -Recurse -Force
}
$targetExe = Join-Path $resolvedOutput "RenameHub.exe"
if (Test-Path -LiteralPath (Join-Path $resolvedOutput "electron.exe")) {
  Move-Item -LiteralPath (Join-Path $resolvedOutput "electron.exe") -Destination $targetExe -Force
}
$defaultApp = Join-Path $resolvedOutput "resources\default_app.asar"
if (Test-Path -LiteralPath $defaultApp) {
  Remove-Item -LiteralPath $defaultApp -Force
}

Write-Step "Copying desktop application resources"
$appDir = Join-Path $resolvedOutput "resources\app"
New-Item -ItemType Directory -Force -Path $appDir | Out-Null
Copy-Item -LiteralPath (Join-Path $desktopDir "src") -Destination (Join-Path $appDir "src") -Recurse -Force
Copy-Item -LiteralPath (Join-Path $desktopDir "assets") -Destination (Join-Path $appDir "assets") -Recurse -Force
$sourcePackage = Get-Content -LiteralPath (Join-Path $desktopDir "package.json") -Raw | ConvertFrom-Json
$packagedPackage = [ordered]@{
  name = $sourcePackage.name
  productName = $sourcePackage.productName
  version = $Version
  private = $true
  description = $sourcePackage.description
  main = $sourcePackage.main
}
[IO.File]::WriteAllText(
  (Join-Path $appDir "package.json"),
  ($packagedPackage | ConvertTo-Json -Depth 5),
  (New-Object Text.UTF8Encoding($false))
)

Write-Step "Copying Local Hub and web assets"
$hubDir = Join-Path $resolvedOutput "resources\hub"
New-Item -ItemType Directory -Force -Path $hubDir | Out-Null
Copy-Item -LiteralPath $hubExe -Destination (Join-Path $hubDir "rh-hub.exe") -Force
Copy-Item -LiteralPath $webRoot -Destination (Join-Path $hubDir "web") -Recurse -Force

Write-Step "Copying Windows service and Explorer shell extension"
Copy-Item -LiteralPath $serviceExe -Destination (Join-Path $resolvedOutput "rh-service.exe") -Force
Copy-Item -LiteralPath $shellExtDll -Destination (Join-Path $resolvedOutput "RenameHubShellExt.dll") -Force
if (Test-Path -LiteralPath $shellExtIcon -PathType Leaf) {
  Copy-Item -LiteralPath $shellExtIcon -Destination (Join-Path $resolvedOutput "RenameHubShellExt.ico") -Force
}
$scriptsDir = Join-Path $resolvedOutput "scripts"
New-Item -ItemType Directory -Force -Path $scriptsDir | Out-Null
Copy-Item -LiteralPath $serviceHelper -Destination (Join-Path $scriptsDir "renamehub-service.ps1") -Force

Write-Step "Branding executable"
$rcedit = Join-Path $repoRoot "build\tools\rcedit\node_modules\rcedit\bin\rcedit-x64.exe"
$icon = Join-Path $desktopDir "assets\icon.ico"
if ((Test-Path -LiteralPath $rcedit) -and (Test-Path -LiteralPath $icon)) {
  & $rcedit $targetExe `
    --set-icon $icon `
    --set-file-version $Version `
    --set-product-version $Version `
    --set-version-string "ProductName" "RenameHub" `
    --set-version-string "FileDescription" "RenameHub 企业文件命名治理平台" `
    --set-version-string "CompanyName" "RenameHub" `
    --set-version-string "OriginalFilename" "RenameHub.exe" `
    --set-version-string "LegalCopyright" "RenameHub" | Out-Null
  if ($LASTEXITCODE -ne 0) {
    Write-Host "rcedit branding failed; continuing with default Electron metadata." -ForegroundColor Yellow
  } else {
    Write-Host "Executable icon and version metadata updated."
  }
} else {
  Write-Host "rcedit or icon not available; skipping executable branding." -ForegroundColor Yellow
}

$readmeTemplate = Get-Content -LiteralPath (Join-Path $repoRoot "packaging\windows\README.template.txt") -Raw -Encoding UTF8
$readme = $readmeTemplate.Replace("__VERSION__", $Version)
[IO.File]::WriteAllText((Join-Path $resolvedOutput "README.txt"), ($readme -replace "`r`n", "`n"), (New-Object Text.UTF8Encoding($true)))

Write-Step "Verifying staged application layout"
$expectedFiles = @(
  "RenameHub.exe",
  "rh-service.exe",
  "RenameHubShellExt.dll",
  "RenameHubShellExt.ico",
  "README.txt",
  "scripts\renamehub-service.ps1",
  "resources\app\package.json",
  "resources\app\src\main.js",
  "resources\app\src\preload.js",
  "resources\app\assets\icon.ico",
  "resources\hub\rh-hub.exe",
  "resources\hub\web\index.html"
)
$missingFiles = @()
foreach ($relative in $expectedFiles) {
  $candidate = Join-Path $resolvedOutput $relative
  if (-not (Test-Path -LiteralPath $candidate -PathType Leaf)) {
    $missingFiles += $relative
  }
}
if ($missingFiles.Count -gt 0) {
  throw ("Staged application is incomplete; missing: " + ($missingFiles -join ", "))
}
Write-Host "Staged layout verified: RenameHub.exe, resources/app, resources/hub, rh-service.exe, RenameHubShellExt.dll, scripts."

$fileCount = (Get-ChildItem -LiteralPath $resolvedOutput -Recurse -File | Measure-Object).Count
$totalMb = [math]::Round(((Get-ChildItem -LiteralPath $resolvedOutput -Recurse -File | Measure-Object -Property Length -Sum).Sum / 1MB), 1)
Write-Host ""
Write-Host "STAGE_OK" -ForegroundColor Green
Write-Host ("  Stage : " + $resolvedOutput)
Write-Host ("  Files : " + $fileCount + " (" + $totalMb + " MB)")
