param(
  [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "dev-common.ps1")

$repoRoot = Get-RepoRoot
$buildRoot = Join-Path $repoRoot "build"
$runDir = Join-Path $buildRoot "run"
$logDir = Join-Path $buildRoot "logs"
$dataDir = Join-Path $buildRoot "dev-data"
$hubExe = Join-Path (Join-Path $buildRoot "bin\Release") "rh-hub.exe"
$webRoot = Join-Path $buildRoot "web"
$hubPort = 18420
$hubUrl = "http://127.0.0.1:$hubPort"

$node = Find-Executable "node.exe"
$npm = Get-NpmExecutable
if (-not $node) { throw "node.exe was not found in PATH." }
if (-not $npm) { throw "npm was not found in PATH." }

if ((-not (Test-Path -LiteralPath $hubExe -PathType Leaf)) -or
    (-not (Test-Path -LiteralPath (Join-Path $webRoot "index.html") -PathType Leaf))) {
  if ($SkipBuild) {
    throw "Local Hub is not built. Run Build All first."
  }
  Write-Step "Build artifacts are missing; running Build All"
  & (Join-Path $PSScriptRoot "build-all.ps1")
}
if (-not (Test-Path -LiteralPath $hubExe -PathType Leaf)) {
  throw "Local Hub is still missing after build."
}

New-Item -ItemType Directory -Force -Path $runDir, $logDir, $dataDir | Out-Null

$healthy = $false
try {
  $health = Invoke-RestMethod -Uri "$hubUrl/api/v1/health" -TimeoutSec 2
  $healthy = [bool]$health.ok
} catch {
  $healthy = $false
}

if (-not $healthy) {
  Write-Step "Starting C++ Local Hub on $hubUrl"
  $hubOut = Join-Path $logDir "local-hub.stdout.log"
  $hubErr = Join-Path $logDir "local-hub.stderr.log"
  $hubProcess = Start-Process -FilePath $hubExe -PassThru -WindowStyle Hidden `
    -ArgumentList @(
      "--host", "127.0.0.1",
      "--port", [string]$hubPort,
      "--web-root", $webRoot,
      "--data-dir", $dataDir
    ) -RedirectStandardOutput $hubOut -RedirectStandardError $hubErr
  Set-Content -LiteralPath (Join-Path $runDir "rh-hub.pid") -Value $hubProcess.Id -Encoding ASCII
  if (-not (Wait-Health -Url "$hubUrl/api/v1/health" -TimeoutSeconds 25)) {
    throw "Local Hub did not become healthy. Check $hubErr"
  }
} else {
  Write-Host "Using the running Local Hub at $hubUrl" -ForegroundColor DarkGray
}

Write-Host ""
Write-Host "Starting Vite dev server: http://127.0.0.1:5173/" -ForegroundColor Cyan
Write-Host "  API calls are proxied to $hubUrl; edit Vue files to see HMR updates." -ForegroundColor DarkGray
Write-Host "  Press Ctrl+C to stop Vite. The Local Hub keeps running; use the Stop All task to stop it." -ForegroundColor DarkGray
Write-Host ""

Push-Location -LiteralPath (Join-Path $repoRoot "apps\web")
try {
  & $npm "run" "dev"
  exit $LASTEXITCODE
} finally {
  Pop-Location
}
