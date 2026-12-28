param(
  [string]$Version = "",
  [int]$ApiPort = 18081,
  [string]$ProjectName = "renamehub",
  [string]$PostgresImage = "docker.m.daocloud.io/library/postgres:16-alpine",
  [string]$GoImage = "docker.m.daocloud.io/library/golang:1.27.5-bookworm",
  [string]$RuntimeImage = "debian:bookworm-slim",
  [string]$Goproxy = "https://goproxy.cn,direct",
  [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "dev-common.ps1")

function Invoke-DockerChecked {
  param([string[]]$Arguments)
  & docker @Arguments
  if ($LASTEXITCODE -ne 0) {
    throw ("docker " + ($Arguments -join " ") + " failed with exit code " + $LASTEXITCODE)
  }
}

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
$apiImage = "renamehub-control-plane:$Version"
$postgresTarget = "renamehub-postgres:16-alpine"

if (-not (Find-Executable "docker.exe")) {
  throw "docker.exe was not found in PATH."
}
if (-not (Invoke-DockerQuiet -DockerExe "docker.exe" -Arguments @("info"))) {
  throw "Docker engine is not running. Start Docker Desktop first."
}

Write-Step "Building Go control plane image $apiImage"
if (-not $SkipBuild) {
  Invoke-DockerChecked -Arguments @(
    "build",
    "-t", $apiImage,
    "--provenance=false",
    "--sbom=false",
    "--build-arg", "GO_IMAGE=$GoImage",
    "--build-arg", "RUNTIME_IMAGE=$RuntimeImage",
    "--build-arg", "GOPROXY=$Goproxy",
    "--build-arg", "VERSION=$Version",
    "--build-arg", "BUILD_ID=$buildId",
    (Join-Path $repoRoot "services\control-plane")
  )
}

Write-Step "Preparing PostgreSQL image $postgresTarget"
if (-not (Invoke-DockerQuiet -DockerExe "docker.exe" -Arguments @("image", "inspect", $PostgresImage))) {
  Write-Host "Pulling $PostgresImage ..."
  Invoke-DockerChecked -Arguments @("pull", $PostgresImage)
}
Invoke-DockerChecked -Arguments @("tag", $PostgresImage, $postgresTarget)

$bundleName = "renamehub-docker-$Version"
$bundleDir = Join-Path (Join-Path $repoRoot "artifacts") (Join-Path "docker-synology" $bundleName)
if (Test-Path -LiteralPath $bundleDir) {
  $resolvedBundle = (Resolve-Path -LiteralPath $bundleDir).Path
  $resolvedRepo = (Resolve-Path -LiteralPath $repoRoot).Path
  if (-not $resolvedBundle.StartsWith($resolvedRepo, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "Refusing to remove bundle directory outside the repository."
  }
  Remove-Item -LiteralPath $resolvedBundle -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $bundleDir | Out-Null

$dbPassword = New-HexSecret -Bytes 24
$adminPassword = New-HexSecret -Bytes 18

$template = Get-Content -LiteralPath (Join-Path $repoRoot "packaging\docker\docker-compose.synology.template.yml") -Raw
$compose = $template.Replace("__RH_PROJECT_NAME__", $ProjectName).Replace("__RH_API_PORT__", [string]$ApiPort).Replace("__RH_DB_PASSWORD__", $dbPassword).Replace("__RH_BOOTSTRAP_ADMIN_PASSWORD__", $adminPassword)
[IO.File]::WriteAllText((Join-Path $bundleDir "docker-compose.yml"), ($compose -replace "`r`n", "`n"), [Text.Encoding]::ASCII)

$tarName = "renamehub-images-$Version.tar"
$tarPath = Join-Path $bundleDir $tarName
Write-Step "Saving images to $tarName"
Invoke-DockerChecked -Arguments @("save", "-o", $tarPath, $apiImage, $postgresTarget)

$notesTemplate = Get-Content -LiteralPath (Join-Path $repoRoot "packaging\docker\deploy-notes.template.txt") -Raw -Encoding UTF8
$readme = $notesTemplate.Replace("__VERSION__", $Version).Replace("__BUILD_ID__", $buildId).Replace("__TAR_NAME__", $tarName).Replace("__API_PORT__", [string]$ApiPort).Replace("__PROJECT_NAME__", $ProjectName).Replace("__API_IMAGE__", $apiImage).Replace("__POSTGRES_TARGET__", $postgresTarget).Replace("__ADMIN_PASSWORD__", $adminPassword)
[IO.File]::WriteAllText((Join-Path $bundleDir "DEPLOY-NOTES.txt"), ($readme -replace "`r`n", "`n"), (New-Object Text.UTF8Encoding($true)))

$checksums = @()
foreach ($file in @($tarName, "docker-compose.yml", "DEPLOY-NOTES.txt")) {
  $hash = (Get-FileHash -LiteralPath (Join-Path $bundleDir $file) -Algorithm SHA256).Hash.ToLowerInvariant()
  $checksums += ($hash + "  " + $file)
}
[IO.File]::WriteAllText((Join-Path $bundleDir "SHA256SUMS.txt"), (($checksums -join "`n") + "`n"), [Text.Encoding]::ASCII)

Write-Host ""
Write-Host "DOCKER_BUNDLE_OK" -ForegroundColor Green
Write-Host ("  Bundle   : " + $bundleDir)
Write-Host ("  Images   : " + $apiImage + ", " + $postgresTarget)
Write-Host ("  API port : " + $ApiPort)
Write-Host ("  Admin    : admin (password is in DEPLOY-NOTES.txt)")
Write-Host ("  Tar size : " + [math]::Round((Get-Item -LiteralPath $tarPath).Length / 1MB, 1) + " MB")
