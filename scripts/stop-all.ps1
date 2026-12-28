param(
  [switch]$SkipDatabase
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "dev-common.ps1")

$repoRoot = Get-RepoRoot
Write-Step "Stopping local app processes"
Stop-LocalAppProcesses

if (-not $SkipDatabase) {
  $envPath = Join-Path $repoRoot ".env"
  $docker = Find-Executable "docker.exe"
  if ($docker -and (Test-Path -LiteralPath $envPath -PathType Leaf)) {
    if (Invoke-DockerQuiet -DockerExe $docker -Arguments @("info")) {
      Write-Step "Stopping the development PostgreSQL container"
      Push-Location -LiteralPath $repoRoot
      try {
        & $docker compose down
      } finally {
        Pop-Location
      }
    }
  }
}

Write-Host "STOP_OK" -ForegroundColor Green
