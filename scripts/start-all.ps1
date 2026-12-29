param(
  [switch]$SkipControlPlane,
  [switch]$NoBrowser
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

function Test-DockerImage {
  param([string]$DockerExe, [string]$ImageName)
  return (Invoke-DockerQuiet -DockerExe $DockerExe -Arguments @("image", "inspect", $ImageName))
}

$repoRoot = Get-RepoRoot
$buildRoot = Join-Path $repoRoot "build"
$runDir = Join-Path $buildRoot "run"
$logDir = Join-Path $buildRoot "logs"
$dataDir = Join-Path $buildRoot "dev-data"
$hubExe = Join-Path (Join-Path $buildRoot "bin\Release") "rh-hub.exe"
$serverExe = Join-Path (Join-Path $buildRoot "bin\control-plane") "rh-server.exe"
$webRoot = Join-Path $buildRoot "web"
$hubPort = 18420
$envPath = Join-Path $repoRoot ".env"

New-Item -ItemType Directory -Force -Path $runDir, $logDir, $dataDir | Out-Null

$missingBuild = $false
if (-not (Test-Path -LiteralPath $hubExe -PathType Leaf)) {
  $missingBuild = $true
}
if (-not (Test-Path -LiteralPath (Join-Path $webRoot "index.html") -PathType Leaf)) {
  $missingBuild = $true
}
if ((-not $SkipControlPlane) -and (-not (Test-Path -LiteralPath $serverExe -PathType Leaf))) {
  $missingBuild = $true
}
if ($missingBuild) {
  Write-Step "Build artifacts are missing; running Build All"
  & (Join-Path $PSScriptRoot "build-all.ps1")
}
if ((-not (Test-Path -LiteralPath $hubExe -PathType Leaf)) -or
    (-not (Test-Path -LiteralPath (Join-Path $webRoot "index.html") -PathType Leaf)) -or
    ((-not $SkipControlPlane) -and (-not (Test-Path -LiteralPath $serverExe -PathType Leaf)))) {
  throw "Build artifacts are still missing after Build All."
}

$values = @{}
if (Test-Path -LiteralPath $envPath -PathType Leaf) {
  $values = Read-DotEnv -Path $envPath
}

$envChanged = $false
if (-not $SkipControlPlane) {
  $docker = Find-Executable "docker.exe"
  if (-not $docker) {
    throw "Docker Desktop is required for the control plane. Use the local-only task if you only need the UI."
  }
  if (-not (Invoke-DockerQuiet -DockerExe $docker -Arguments @("info"))) {
    throw "Docker engine is not running. Start Docker Desktop, then retry."
  }

  $defaults = @{
    RH_API_PORT = "18081"
    RH_DB_PORT = "55433"
    RH_BOOTSTRAP_ADMIN_NAME = "admin"
    RH_BOOTSTRAP_ADMIN_DISPLAY = "Administrator"
    RH_SESSION_TTL_HOURS = "168"
  }
  foreach ($key in $defaults.Keys) {
    if (-not $values.ContainsKey($key) -or -not $values[$key]) {
      $values[$key] = $defaults[$key]
      $envChanged = $true
    }
  }
  if (-not $values.ContainsKey("RH_DB_PASSWORD") -or -not $values["RH_DB_PASSWORD"]) {
    $values["RH_DB_PASSWORD"] = New-HexSecret -Bytes 24
    $envChanged = $true
  }
  if (-not $values.ContainsKey("RH_BOOTSTRAP_ADMIN_PASSWORD") -or -not $values["RH_BOOTSTRAP_ADMIN_PASSWORD"]) {
    $values["RH_BOOTSTRAP_ADMIN_PASSWORD"] = New-HexSecret -Bytes 18
    $envChanged = $true
  }
  if (-not $values.ContainsKey("RH_POSTGRES_IMAGE") -or -not $values["RH_POSTGRES_IMAGE"]) {
    if (Test-DockerImage -DockerExe $docker -ImageName "postgres:16-alpine") {
      $values["RH_POSTGRES_IMAGE"] = "postgres:16-alpine"
    } elseif (Test-DockerImage -DockerExe $docker -ImageName "docker.m.daocloud.io/library/postgres:16-alpine") {
      $values["RH_POSTGRES_IMAGE"] = "docker.m.daocloud.io/library/postgres:16-alpine"
    } else {
      $values["RH_POSTGRES_IMAGE"] = "postgres:16-alpine"
    }
    $envChanged = $true
  }
}

if ($envChanged -or (-not (Test-Path -LiteralPath $envPath -PathType Leaf))) {
  Write-DotEnv -Path $envPath -Values $values
}

if ($SkipControlPlane) {
  Stop-LocalHubProcesses
} else {
  Stop-LocalAppProcesses
}

try {
  if (-not $SkipControlPlane) {
    Write-Step "Starting PostgreSQL container"
    $docker = Find-Executable "docker.exe"
    Invoke-Checked $docker @("compose", "up", "-d", "db") $repoRoot
    $databaseReady = $false
    for ($attempt = 0; $attempt -lt 60; $attempt++) {
      if (Invoke-DockerQuiet -DockerExe $docker -Arguments @("compose", "exec", "-T", "db", "pg_isready", "-U", "renamehub", "-d", "renamehub")) {
        $databaseReady = $true
        break
      }
      Start-Sleep -Milliseconds 1000
    }
    if (-not $databaseReady) {
      throw "PostgreSQL container did not become ready."
    }

    Write-Step "Starting Go control plane"
    $apiPort = [int]$values["RH_API_PORT"]
    Assert-PortFree -Port $apiPort -Label "Control plane"
    $dbPort = [int]$values["RH_DB_PORT"]
    $escapedPassword = [uri]::EscapeDataString($values["RH_DB_PASSWORD"])
    $env:RH_DATABASE_URL = "postgres://renamehub:" + $escapedPassword + "@127.0.0.1:" + $dbPort + "/renamehub?sslmode=disable"
    $env:RH_HTTP_ADDR = "127.0.0.1:" + $apiPort
    $env:RH_WEB_ROOT = Join-Path $repoRoot "services\control-plane\web"
    $env:RH_BOOTSTRAP_ADMIN_NAME = $values["RH_BOOTSTRAP_ADMIN_NAME"]
    $env:RH_BOOTSTRAP_ADMIN_DISPLAY = $values["RH_BOOTSTRAP_ADMIN_DISPLAY"]
    $env:RH_BOOTSTRAP_ADMIN_PASSWORD = $values["RH_BOOTSTRAP_ADMIN_PASSWORD"]
    $env:RH_SESSION_TTL_HOURS = $values["RH_SESSION_TTL_HOURS"]
    $serverOut = Join-Path $logDir "control-plane.stdout.log"
    $serverErr = Join-Path $logDir "control-plane.stderr.log"
    $serverProcess = Start-Process -FilePath $serverExe -PassThru -WindowStyle Hidden `
      -RedirectStandardOutput $serverOut -RedirectStandardError $serverErr
    Set-Content -LiteralPath (Join-Path $runDir "rh-server.pid") -Value $serverProcess.Id -Encoding ASCII
    if (-not (Wait-Health -Url ("http://127.0.0.1:" + $apiPort + "/api/v1/health") -TimeoutSeconds 40)) {
      if (Test-Path -LiteralPath $serverOut) {
        Write-Host "--- control-plane stdout ---" -ForegroundColor Yellow
        Get-Content -LiteralPath $serverOut -Tail 30 | ForEach-Object { Write-Host $_ }
      }
      if (Test-Path -LiteralPath $serverErr) {
        Write-Host "--- control-plane stderr ---" -ForegroundColor Yellow
        Get-Content -LiteralPath $serverErr -Tail 30 | ForEach-Object { Write-Host $_ }
      }
      throw "Control plane did not become healthy."
    }
    Write-Host ("Control plane ready at http://127.0.0.1:" + $apiPort + "/") -ForegroundColor Green
  }

  Write-Step "Starting C++ Local Hub"
  $hubHealthUrl = "http://127.0.0.1:" + $hubPort + "/api/v1/health"
  if (Wait-Health -Url $hubHealthUrl -TimeoutSeconds 15) {
    Write-Host ("Local Hub is already healthy on port " + $hubPort + " (for example, restarted by the RenameHubAgent service).") -ForegroundColor DarkGray
  } else {
  Assert-PortFree -Port $hubPort -Label "Local Hub"
  $hubArguments = @(
    "--host", "127.0.0.1",
    "--port", [string]$hubPort,
    "--web-root", $webRoot,
    "--data-dir", $dataDir
  )
  $hubArgumentLine = ($hubArguments | ForEach-Object { Quote-Argument ([string]$_) }) -join " "
  $hubOut = Join-Path $logDir "local-hub.stdout.log"
  $hubErr = Join-Path $logDir "local-hub.stderr.log"
  $hubProcess = Start-Process -FilePath $hubExe -ArgumentList $hubArgumentLine -PassThru -WindowStyle Hidden `
    -RedirectStandardOutput $hubOut -RedirectStandardError $hubErr
  Set-Content -LiteralPath (Join-Path $runDir "rh-hub.pid") -Value $hubProcess.Id -Encoding ASCII
  if (-not (Wait-Health -Url ("http://127.0.0.1:" + $hubPort + "/api/v1/health") -TimeoutSeconds 30)) {
    if (Test-Path -LiteralPath $hubOut) {
      Write-Host "--- local-hub stdout ---" -ForegroundColor Yellow
      Get-Content -LiteralPath $hubOut -Tail 30 | ForEach-Object { Write-Host $_ }
    }
    if (Test-Path -LiteralPath $hubErr) {
      Write-Host "--- local-hub stderr ---" -ForegroundColor Yellow
      Get-Content -LiteralPath $hubErr -Tail 30 | ForEach-Object { Write-Host $_ }
    }
    throw "Local Hub did not become healthy."
  }
  }

  $localUrl = "http://127.0.0.1:" + $hubPort + "/"
  Write-Host ""
  Write-Host "START_OK" -ForegroundColor Green
  Write-Host ("  Local workbench : " + $localUrl)
  if (-not $SkipControlPlane) {
    Write-Host ("  Control plane   : http://127.0.0.1:" + $values["RH_API_PORT"] + "/")
    Write-Host ("  PostgreSQL      : 127.0.0.1:" + $values["RH_DB_PORT"])
    Write-Host ("  Dev admin       : " + $values["RH_BOOTSTRAP_ADMIN_NAME"] + " (password is in .env)")
  } else {
    Write-Host "  Control plane   : skipped (local-only mode)" -ForegroundColor DarkGray
  }
  Write-Host ("  Logs            : " + $logDir)

  if (-not $NoBrowser) {
    Start-Process $localUrl
  }
} catch {
  Write-Host ("START_FAILED: " + $_.Exception.Message) -ForegroundColor Red
  Stop-LocalAppProcesses
  exit 1
}
