param(
  [switch]$AttachOnly
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "dev-common.ps1")

$repoRoot = Get-RepoRoot
$desktopDir = Join-Path $repoRoot "apps\desktop"
$electronExe = Join-Path $desktopDir "node_modules\electron\dist\electron.exe"
$hubExe = Join-Path (Join-Path $repoRoot "build\bin\Release") "rh-hub.exe"
$webRoot = Join-Path $repoRoot "build\web"

if (-not (Test-Path -LiteralPath $electronExe -PathType Leaf)) {
  Write-Step "Electron runtime is missing; running Build All"
  & (Join-Path $PSScriptRoot "build-all.ps1")
}
if (-not (Test-Path -LiteralPath $electronExe -PathType Leaf)) {
  throw "Electron runtime is still missing. Run Build All and check the Electron download."
}
if ((-not (Test-Path -LiteralPath $hubExe -PathType Leaf)) -or
    (-not (Test-Path -LiteralPath (Join-Path $webRoot "index.html") -PathType Leaf))) {
  Write-Step "Build artifacts are missing; running Build All"
  & (Join-Path $PSScriptRoot "build-all.ps1")
}

if ($AttachOnly) {
  $running = $false
  try {
    $health = Invoke-RestMethod -Uri "http://127.0.0.1:18420/api/v1/health" -TimeoutSec 2
    $running = [bool]$health.ok
  } catch {
    $running = $false
  }
  if (-not $running) {
    throw "AttachOnly requires a running Local Hub at http://127.0.0.1:18420."
  }
}

$node = Find-Executable "node.exe"
if (-not $node) {
  throw "node.exe was not found in PATH."
}

Write-Host ""
Write-Host "Starting RenameHub desktop shell..." -ForegroundColor Cyan
Write-Host "  The desktop app will attach to a running Local Hub, or start its own on 127.0.0.1:18420."
Push-Location -LiteralPath $desktopDir
try {
  & $node "scripts\start.mjs"
} finally {
  Pop-Location
}
