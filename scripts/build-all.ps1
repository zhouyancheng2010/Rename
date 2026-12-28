param(
  [switch]$SkipTests
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "dev-common.ps1")

function Invoke-Checked {
  param(
    [string]$FilePath,
    [string[]]$Arguments,
    [string]$WorkingDirectory
  )
  Push-Location -LiteralPath $WorkingDirectory
  $exitCode = 0
  try {
    & $FilePath @Arguments
    $exitCode = $LASTEXITCODE
  } finally {
    Pop-Location
  }
  if ($exitCode -ne 0) {
    throw ("Command failed with exit code " + $exitCode + ": " + $FilePath)
  }
}

$repoRoot = Get-RepoRoot
$version = (Get-Content -LiteralPath (Join-Path $repoRoot "VERSION") -Raw).Trim()
$commit = "unknown"
try {
  $gitCommit = & git -C $repoRoot rev-parse --short HEAD 2>$null
  if ($LASTEXITCODE -eq 0 -and $gitCommit) {
    $commit = $gitCommit.Trim()
  }
} catch {
}
$buildId = if ($commit -eq "unknown") { $version + "-dev" } else { $version + "-" + $commit }

$cmake = Find-Executable "cmake.exe"
$ctest = Find-Executable "ctest.exe"
$node = Find-Executable "node.exe"
$npm = Get-NpmExecutable
$go = Get-GoExecutable
if (-not $cmake) { throw "cmake.exe was not found in PATH." }
if (-not $ctest) { throw "ctest.exe was not found in PATH." }
if (-not $node) { throw "node.exe was not found in PATH." }
if (-not $npm) { throw "npm was not found in PATH." }
if (-not $go) { throw "go.exe was not found. Install Go or set RH_GO_EXE." }

$buildRoot = Join-Path $repoRoot "build"
$webBuildRoot = Join-Path $repoRoot "apps\web"
$frontendDist = Join-Path $webBuildRoot "dist"
$webStage = Join-Path $buildRoot "web"
$serverOutputDir = Join-Path $buildRoot "bin\control-plane"
New-Item -ItemType Directory -Force -Path $buildRoot, $serverOutputDir | Out-Null

Write-Host ("RenameHub build | version " + $version + " | commit " + $commit)

Write-Step "Stopping local app processes to unlock binaries"
Stop-LocalAppProcesses

Write-Step "Building C++ engine and Local Hub"
Invoke-Checked $cmake @(
  "-S", $repoRoot,
  "-B", (Join-Path $repoRoot "build"),
  "-G", "Visual Studio 17 2022",
  "-A", "x64",
  ("-DRH_GIT_COMMIT=" + $commit)
) $repoRoot
Invoke-Checked $cmake @(
  "--build", (Join-Path $repoRoot "build"),
  "--config", "Release",
  "--parallel", "4"
) $repoRoot
if (-not $SkipTests) {
  Invoke-Checked $ctest @(
    "--test-dir", (Join-Path $repoRoot "build"),
    "-C", "Release",
    "--output-on-failure"
  ) $repoRoot
}

Write-Step "Installing and building Vue frontend"
if (-not $env:npm_config_cache) {
  $env:npm_config_cache = Join-Path $buildRoot ".npm-cache"
}
New-Item -ItemType Directory -Force -Path $env:npm_config_cache | Out-Null
Invoke-Checked $npm @("install", "--no-audit", "--no-fund") $webBuildRoot
Invoke-Checked $npm @("run", "build") $webBuildRoot
if (-not (Test-Path -LiteralPath (Join-Path $frontendDist "index.html") -PathType Leaf)) {
  throw "Frontend build did not produce dist/index.html."
}
$frontendIndex = Get-Content -LiteralPath (Join-Path $frontendDist "index.html") -Raw
if ($frontendIndex -notmatch "__RH_TOKEN__") {
  throw "Frontend index.html is missing the __RH_TOKEN__ bootstrap marker."
}

$resolvedRepo = (Resolve-Path -LiteralPath $repoRoot).Path
$resolvedStageParent = (Resolve-Path -LiteralPath $buildRoot).Path
$resolvedWebStage = [System.IO.Path]::Combine($resolvedStageParent, "web")
if (-not $resolvedWebStage.StartsWith($resolvedRepo, [System.StringComparison]::OrdinalIgnoreCase)) {
  throw "Refusing to replace web stage outside the repository."
}
if (Test-Path -LiteralPath $webStage) {
  Remove-Item -LiteralPath $webStage -Recurse -Force
}
Copy-Item -LiteralPath $frontendDist -Destination $webStage -Recurse -Force

Write-Step "Installing Electron desktop shell"
$desktopDir = Join-Path $repoRoot "apps\desktop"
$electronExe = Join-Path $desktopDir "node_modules\electron\dist\electron.exe"
if (-not $env:electron_config_cache) {
  $env:electron_config_cache = Join-Path $buildRoot ".electron-cache"
}
New-Item -ItemType Directory -Force -Path $env:electron_config_cache | Out-Null
Invoke-Checked $npm @("install", "--no-audit", "--no-fund") $desktopDir
Invoke-Checked $node @("node_modules\\electron\\install.js") $desktopDir
if (-not (Test-Path -LiteralPath $electronExe -PathType Leaf)) {
  throw "Electron runtime was not installed. Check the Electron download or set ELECTRON_MIRROR."
}

Write-Step "Testing and building Go control plane"
$goWorkDir = Join-Path $repoRoot "services\control-plane"
if (-not $SkipTests) {
  Invoke-Checked $go @("test", "-vet=off", "-count=1", "./...") $goWorkDir
}
$goBinary = Join-Path $serverOutputDir "rh-server.exe"
$ldflags = "-s -w -X main.version=" + $version + " -X main.buildID=" + $buildId
Invoke-Checked $go @("build", "-trimpath", "-ldflags", $ldflags, "-o", $goBinary, "./cmd/rh-server") $goWorkDir

if (-not (Test-Path -LiteralPath (Join-Path $buildRoot "bin\Release\rh-hub.exe") -PathType Leaf)) {
  throw "C++ Local Hub binary was not produced."
}

Write-Host ""
Write-Host "BUILD_OK" -ForegroundColor Green
Write-Host ("  C++ Local Hub : " + (Join-Path $buildRoot "bin\Release\rh-hub.exe"))
Write-Host ("  Go Control API: " + $goBinary)
Write-Host ("  Web staging   : " + $webStage)
Write-Host ("  Electron      : " + $electronExe)
Write-Host ("  Build ID      : " + $buildId)
