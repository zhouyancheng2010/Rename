param(
  [string]$Version = "",
  [int]$ApiPort = 18081,
  [string]$ApiBindAddress = "0.0.0.0",
  [string]$ProjectName = "renamehub",
  [string]$OutputDir = "",
  [string]$PostgresImage = "docker.m.daocloud.io/library/postgres:16-alpine",
  [string]$GoImage = "docker.m.daocloud.io/library/golang:1.27.5-bookworm",
  [string]$RuntimeImage = "debian:bookworm-slim",
  [string]$Goproxy = "https://goproxy.cn,direct",
  [switch]$AllowSelfRegistration,
  [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "dev-common.ps1")

# Any terminating error (including docker failures) must produce a non-zero
# exit code and clean up a partially written bundle directory.
trap {
  $message = $_.Exception.Message
  if ($script:PartialBundleDir -and (Test-Path -LiteralPath $script:PartialBundleDir)) {
    try {
      $repoRootForCleanup = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot "..")).Path
      $resolvedPartial = (Resolve-Path -LiteralPath $script:PartialBundleDir).Path
      if ($resolvedPartial.StartsWith(($repoRootForCleanup.TrimEnd('\') + '\'), [System.StringComparison]::OrdinalIgnoreCase)) {
        Remove-Item -LiteralPath $resolvedPartial -Recurse -Force -ErrorAction SilentlyContinue
      }
    } catch {
    }
  }
  Write-Host ("ERROR: " + $message) -ForegroundColor Red
  exit 1
}

$script:DockerExe = ""
$script:PartialBundleDir = ""

# docker build / pull / save write progress to stderr. With Windows PowerShell
# 5.1, capturing `2>&1` under ErrorActionPreference=Stop can turn those progress
# lines into terminating NativeCommandError records and make the script misjudge
# a successful build. This helper temporarily relaxes the preference, captures
# both streams, prints every line as normal host output, and decides success
# only from docker's real exit code.
function Invoke-DockerChecked {
  param(
    [string[]]$Arguments,
    [string]$Label = "docker"
  )
  $previous = $ErrorActionPreference
  $ErrorActionPreference = "Continue"
  try {
    & $script:DockerExe @Arguments 2>&1 | ForEach-Object {
      if ($_ -is [System.Management.Automation.ErrorRecord]) {
        $text = ""
        if ($_.Exception -and $_.Exception.Message) {
          $text = [string]$_.Exception.Message
        }
        if (-not $text -and $_.TargetObject) {
          $text = [string]$_.TargetObject
        }
        if (-not $text) {
          $text = [string]$_
        }
        # Native stderr chunks sometimes surface as an empty RemoteException
        # placeholder; do not print noise for those.
        if ($text -and ($text -ne "System.Management.Automation.RemoteException")) {
          Write-Host $text
        }
      } else {
        Write-Host ([string]$_)
      }
    }
    $code = $LASTEXITCODE
  } finally {
    $ErrorActionPreference = $previous
  }
  if ($code -ne 0) {
    throw ($Label + " failed with exit code " + $code + ": " + ($Arguments -join " "))
  }
}

function Remove-RepoDirectory {
  param([string]$Path, [string]$RepoRoot)
  if (-not (Test-Path -LiteralPath $Path)) {
    return
  }
  $resolved = (Resolve-Path -LiteralPath $Path).Path
  $resolvedRepo = (Resolve-Path -LiteralPath $RepoRoot).Path
  if (-not $resolved.StartsWith(($resolvedRepo.TrimEnd('\') + '\'), [System.StringComparison]::OrdinalIgnoreCase)) {
    throw ("Refusing to remove a directory outside the repository: " + $resolved)
  }
  Remove-Item -LiteralPath $resolved -Recurse -Force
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
$selfRegistration = if ($AllowSelfRegistration) { "1" } else { "0" }

$bindAddressOk = ($ApiBindAddress -eq '0.0.0.0') -or ($ApiBindAddress -eq '127.0.0.1')
if (-not $bindAddressOk -and ($ApiBindAddress -match '^\d{1,3}(\.\d{1,3}){3}$')) {
  $bindAddressOk = $true
  foreach ($octet in $ApiBindAddress.Split('.')) {
    $number = 0
    if (-not [int]::TryParse($octet, [ref]$number)) {
      $bindAddressOk = $false
    } elseif ($number -lt 0 -or $number -gt 255) {
      $bindAddressOk = $false
    }
  }
}
if (-not $bindAddressOk) {
  throw ("Invalid -ApiBindAddress '" + $ApiBindAddress + "'. Use 0.0.0.0, 127.0.0.1 or a specific IPv4 address.")
}
if ($ApiPort -lt 1 -or $ApiPort -gt 65535) {
  throw ("Invalid -ApiPort " + $ApiPort + ".")
}
if ($ProjectName -notmatch '^[a-zA-Z0-9][a-zA-Z0-9_-]*$') {
  throw ("Invalid -ProjectName '" + $ProjectName + "'. Use letters, digits, '-' and '_'.")
}
if ($AllowSelfRegistration) {
  Write-Host "WARNING: self-registration is enabled in the generated compose file (RH_ALLOW_SELF_REGISTRATION=1). New accounts get the operator role." -ForegroundColor Yellow
}

$dockerExe = Find-Executable "docker.exe"
if (-not $dockerExe) {
  throw "docker.exe was not found in PATH."
}
$script:DockerExe = $dockerExe
if (-not (Invoke-DockerQuiet -DockerExe $dockerExe -Arguments @("info"))) {
  throw "Docker engine is not running. Start Docker Desktop first."
}

Write-Step "Building Go control plane image $apiImage"
if (-not $SkipBuild) {
  Invoke-DockerChecked -Label "docker build" -Arguments @(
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
} else {
  if (-not (Invoke-DockerQuiet -DockerExe $dockerExe -Arguments @("image", "inspect", $apiImage))) {
    throw ("-SkipBuild was set but image " + $apiImage + " does not exist locally.")
  }
  Write-Host ("Using existing image " + $apiImage + " (-SkipBuild).")
}

Write-Step "Preparing PostgreSQL image $postgresTarget"
if (-not (Invoke-DockerQuiet -DockerExe $dockerExe -Arguments @("image", "inspect", $PostgresImage))) {
  Write-Host "Pulling $PostgresImage ..."
  Invoke-DockerChecked -Label "docker pull" -Arguments @("pull", $PostgresImage)
}
Invoke-DockerChecked -Label "docker tag" -Arguments @("tag", $PostgresImage, $postgresTarget)

$bundleName = "renamehub-docker-$Version"
if ($OutputDir) {
  $bundleRoot = $OutputDir
  if (-not [IO.Path]::IsPathRooted($bundleRoot)) {
    $bundleRoot = Join-Path $repoRoot $bundleRoot
  }
  $bundleRoot = [IO.Path]::GetFullPath($bundleRoot)
} else {
  $bundleRoot = Join-Path (Join-Path $repoRoot "artifacts") "docker-synology"
}
$resolvedRepoRoot = (Resolve-Path -LiteralPath $repoRoot).Path
if (-not $bundleRoot.StartsWith(($resolvedRepoRoot.TrimEnd('\') + '\'), [System.StringComparison]::OrdinalIgnoreCase)) {
  throw ("Output directory must stay inside the repository: " + $bundleRoot)
}
$bundleDir = Join-Path $bundleRoot $bundleName
$partialDir = $bundleDir + ".partial"
$script:PartialBundleDir = $partialDir
Remove-RepoDirectory -Path $partialDir -RepoRoot $repoRoot
New-Item -ItemType Directory -Force -Path $partialDir | Out-Null

$dbPassword = New-HexSecret -Bytes 24
$adminPassword = New-HexSecret -Bytes 18

$template = Get-Content -LiteralPath (Join-Path $repoRoot "packaging\docker\docker-compose.synology.template.yml") -Raw -Encoding UTF8
$compose = $template.Replace("__RH_PROJECT_NAME__", $ProjectName).Replace("__RH_API_PORT__", [string]$ApiPort).Replace("__RH_API_BIND__", $ApiBindAddress).Replace("__RH_ALLOW_SELF_REGISTRATION__", $selfRegistration).Replace("renamehub-control-plane:0.1.0", $apiImage).Replace("__RH_DB_PASSWORD__", $dbPassword).Replace("__RH_BOOTSTRAP_ADMIN_PASSWORD__", $adminPassword)
$composePath = Join-Path $partialDir "docker-compose.yml"
[IO.File]::WriteAllText($composePath, ($compose -replace "`r`n", "`n"), [Text.Encoding]::ASCII)

Write-Step "Validating generated docker-compose.yml"
Invoke-DockerChecked -Label "docker compose config" -Arguments @("compose", "-f", $composePath, "config", "-q")

$tarName = "renamehub-images-$Version.tar"
$tarPath = Join-Path $partialDir $tarName
Write-Step "Saving images to $tarName"
Invoke-DockerChecked -Label "docker save" -Arguments @("save", "-o", $tarPath, $apiImage, $postgresTarget)

$notesTemplate = Get-Content -LiteralPath (Join-Path $repoRoot "packaging\docker\deploy-notes.template.txt") -Raw -Encoding UTF8
$readme = $notesTemplate.Replace("__VERSION__", $Version).Replace("__BUILD_ID__", $buildId).Replace("__TAR_NAME__", $tarName).Replace("__API_PORT__", [string]$ApiPort).Replace("__PROJECT_NAME__", $ProjectName).Replace("__API_IMAGE__", $apiImage).Replace("__POSTGRES_TARGET__", $postgresTarget).Replace("__ADMIN_PASSWORD__", $adminPassword)
[IO.File]::WriteAllText((Join-Path $partialDir "DEPLOY-NOTES.txt"), ($readme -replace "`r`n", "`n"), (New-Object Text.UTF8Encoding($true)))

$checksums = @()
foreach ($file in @($tarName, "docker-compose.yml", "DEPLOY-NOTES.txt")) {
  $hash = (Get-FileHash -LiteralPath (Join-Path $partialDir $file) -Algorithm SHA256).Hash.ToLowerInvariant()
  $checksums += ($hash + "  " + $file)
}
[IO.File]::WriteAllText((Join-Path $partialDir "SHA256SUMS.txt"), (($checksums -join "`n") + "`n"), [Text.Encoding]::ASCII)

# Publish only after every artifact was produced successfully.
Remove-RepoDirectory -Path $bundleDir -RepoRoot $repoRoot
Move-Item -LiteralPath $partialDir -Destination $bundleDir
$script:PartialBundleDir = ""

Write-Host ""
Write-Host "DOCKER_BUNDLE_OK" -ForegroundColor Green
Write-Host ("  Bundle   : " + $bundleDir)
Write-Host ("  Images   : " + $apiImage + ", " + $postgresTarget)
Write-Host ("  API port : " + $ApiBindAddress + ":" + $ApiPort)
Write-Host ("  Self-reg : " + $(if ($AllowSelfRegistration) { "ENABLED (RH_ALLOW_SELF_REGISTRATION=1)" } else { "disabled (RH_ALLOW_SELF_REGISTRATION=0)" }))
Write-Host ("  Admin    : admin (password is in DEPLOY-NOTES.txt)")
Write-Host ("  Tar size : " + [math]::Round((Get-Item -LiteralPath (Join-Path $bundleDir $tarName)).Length / 1MB, 1) + " MB")
