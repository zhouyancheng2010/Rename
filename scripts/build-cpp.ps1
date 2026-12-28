param(
  [switch]$SkipTests
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "dev-common.ps1")

$repoRoot = Get-RepoRoot
$cmake = Find-Executable "cmake.exe"
$ctest = Find-Executable "ctest.exe"
if (-not $cmake) { throw "cmake.exe was not found in PATH." }
if (-not $ctest) { throw "ctest.exe was not found in PATH." }

$commit = "unknown"
try {
  $gitCommit = & git -C $repoRoot rev-parse --short HEAD 2>$null
  if ($LASTEXITCODE -eq 0 -and $gitCommit) {
    $commit = $gitCommit.Trim()
  }
} catch {
}

Write-Step "Stopping local app processes to unlock binaries"
Stop-LocalAppProcesses

Write-Step "Building C++ engine and Local Hub"
Push-Location -LiteralPath $repoRoot
try {
  & $cmake -S $repoRoot -B (Join-Path $repoRoot "build") -G "Visual Studio 17 2022" -A x64 "-DRH_GIT_COMMIT=$commit"
  if ($LASTEXITCODE -ne 0) { throw "CMake configure failed." }
  & $cmake --build (Join-Path $repoRoot "build") --config Release --parallel 4
  if ($LASTEXITCODE -ne 0) { throw "CMake build failed." }
  if (-not $SkipTests) {
    & $ctest --test-dir (Join-Path $repoRoot "build") -C Release --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw "C++ tests failed." }
  }
} finally {
  Pop-Location
}

Write-Host "CPP_BUILD_OK" -ForegroundColor Green
