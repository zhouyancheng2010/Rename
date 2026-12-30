<#
.SYNOPSIS
  Isolated Docker Compose smoke test for the hardened RenameHub control-plane
  image and Compose template (DEP-014).

.DESCRIPTION
  Renders packaging/docker/docker-compose.synology.template.yml into a throwaway
  compose file under build\docker-verify\<project>\ and starts an isolated
  Compose project on a loopback port (default 18083) with its own named volumes.
  The project name must start with "renamehub-dep014-" so it can never collide
  with the real "renamehub" / "renamehub-m0" projects or the renamehub-m0-db-1
  container.

  The script verifies:
    * image/compose start, API health and container health checks;
    * non-root user (10001), read-only root filesystem, dropped capabilities,
      no-new-privileges, restart policy, memory/CPU limits and log rotation;
    * API port is published on 127.0.0.1 only; PostgreSQL is not published;
    * writable /app/backups volume and /tmp tmpfs, read-only /app;
    * admin login and /api/v1/auth/me (credentials are never written to logs or
      evidence);
    * self-registration is disabled (RH_ALLOW_SELF_REGISTRATION=0);
    * container auto-restart after `docker kill` and database restart recovery
      with login still working (volume persistence);
    * the existing renamehub-m0-db-1 container is unchanged;
    * cleanup removes the isolated project containers and volumes.

  Use -DryRun to print the plan and current Docker state only. -KeepRunning
  leaves the test project running for manual inspection.

  Examples:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-docker-compose.ps1 -ImageTag renamehub-control-plane:0.1.0
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-docker-compose.ps1 -ImageTag renamehub-control-plane:dep014-test -ApiPort 18083 -DryRun
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-docker-compose.ps1 -ImageTag renamehub-control-plane:dep014-test -KeepRunning

.NOTES
  ASCII-only so Windows PowerShell 5.1 reads it consistently on any code page.
  Requires Docker Desktop/engine and the images renamehub-control-plane:<tag>
  and renamehub-postgres:16-alpine to exist locally. No image is built here.
#>
[CmdletBinding()]
param(
  [string]$ImageTag = "renamehub-control-plane:0.1.0",
  [string]$ProjectName = "",
  [int]$ApiPort = 18083,
  [string]$BindAddress = "127.0.0.1",
  [string]$EvidenceDir = "",
  [int]$TimeoutSeconds = 240,
  [switch]$KeepRunning,
  [switch]$DryRun
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'install-verify-common.ps1')
. (Join-Path $PSScriptRoot 'dev-common.ps1')

$repoRoot = Get-RhRepoRoot
$environment = Get-RhEnvironmentInfo -HubPort $ApiPort
$checks = New-RhCheckList
$notes = New-Object System.Collections.Generic.List[string]
$data = [ordered]@{}
$exitCode = 0
$hasFailure = $false
$dockerExe = Find-Executable 'docker.exe'
$projectStarted = $false
$composePath = ''
$workDir = ''
$apiContainerId = ''
$dbContainerId = ''
$dbPassword = New-HexSecret -Bytes 24
$adminPassword = New-HexSecret -Bytes 18
$expectedVersion = '0.1.0'
$versionFile = Join-Path $repoRoot 'VERSION'
if (Test-Path -LiteralPath $versionFile -PathType Leaf) {
  $expectedVersion = ([IO.File]::ReadAllText($versionFile, [Text.Encoding]::UTF8)).Trim()
}
$metadata = [ordered]@{
  Mode = 'DockerComposeSmoke'
  ImageTag = $ImageTag
  ProjectName = $ProjectName
  ApiPort = $ApiPort
  BindAddress = $BindAddress
  KeepRunning = [bool]$KeepRunning
}

function Protect-RhText {
  param([string]$Text)
  if ($null -eq $Text) {
    return ''
  }
  $value = [string]$Text
  if ($dbPassword) { $value = $value.Replace($dbPassword, '<redacted>') }
  if ($adminPassword) { $value = $value.Replace($adminPassword, '<redacted>') }
  $value = [regex]::Replace($value, 'postgres://renamehub:[^@\s"]+@', 'postgres://renamehub:<redacted>@')
  $value = [regex]::Replace($value, '(?i)(password|passwd|secret|token|rh-token)\s*[=:]\s*[^\s"'']+', '$1=<redacted>')
  return $value
}

function Save-RhEvidenceText {
  param([string]$Name, [string]$Content)
  Save-RhTextFile -Path (Join-Path $evidence $Name) -Content (Protect-RhText -Text $Content)
}

function Invoke-DockerCapture {
  param([string[]]$Arguments, [int]$TimeoutSeconds = 0)
  $previous = $ErrorActionPreference
  $ErrorActionPreference = 'Continue'
  try {
    $lines = @()
    $lines = & $dockerExe @Arguments 2>&1 | ForEach-Object {
      if ($_ -is [System.Management.Automation.ErrorRecord]) {
        $text = ''
        if ($_.Exception -and $_.Exception.Message) { $text = [string]$_.Exception.Message }
        if (-not $text -and $_.TargetObject) { $text = [string]$_.TargetObject }
        if ($text -and ($text -ne 'System.Management.Automation.RemoteException')) { $text }
      } else {
        [string]$_
      }
    }
    $code = $LASTEXITCODE
  } finally {
    $ErrorActionPreference = $previous
  }
  return [pscustomobject]@{
    ExitCode = [int]$code
    Output = @($lines)
    Text = (@($lines) -join "`n").Trim()
  }
}

function Get-RhComposeContainerId {
  param([string]$Service)
  $result = Invoke-DockerCapture -Arguments @('compose', '-f', $composePath, '-p', $ProjectName, 'ps', '-q', $Service)
  if ($result.ExitCode -ne 0) {
    return ''
  }
  return $result.Text.Trim()
}

function Get-RhContainerInspect {
  param([string]$ContainerId)
  if (-not $ContainerId) {
    return $null
  }
  $result = Invoke-DockerCapture -Arguments @('inspect', $ContainerId)
  if ($result.ExitCode -ne 0) {
    return $null
  }
  try {
    $parsed = $result.Text | ConvertFrom-Json
    if ($parsed -is [array]) {
      return $parsed[0]
    }
    return $parsed
  } catch {
    return $null
  }
}

function Get-RhDockerHealth {
  param([string]$ContainerId)
  if (-not $ContainerId) {
    return ''
  }
  $result = Invoke-DockerCapture -Arguments @('inspect', '--format', '{{if .State.Health}}{{.State.Health.Status}}{{else}}none{{end}}', $ContainerId)
  if ($result.ExitCode -ne 0) {
    return ''
  }
  return $result.Text.Trim()
}

function Get-RhDockerStatus {
  param([string]$ContainerId)
  if (-not $ContainerId) {
    return ''
  }
  $result = Invoke-DockerCapture -Arguments @('inspect', '--format', '{{.State.Status}}', $ContainerId)
  if ($result.ExitCode -ne 0) {
    return ''
  }
  return $result.Text.Trim()
}

function Test-RhDockerLogin {
  param([int]$Port, [string]$AdminPassword)
  $result = [pscustomobject]@{ LoginOk = $false; MeOk = $false; Error = '' }
  try {
    $body = @{ name = 'admin'; pass = $AdminPassword } | ConvertTo-Json -Compress
    $login = Invoke-RestMethod -Uri ('http://127.0.0.1:' + $Port + '/api/v1/auth/login') -Method Post -ContentType 'application/json' -Body $body -TimeoutSec 10 -ErrorAction Stop
    $token = ''
    if ($login -and $login.data -and $login.data.token) {
      $token = [string]$login.data.token
    }
    $result.LoginOk = ($login.ok -eq $true) -and [bool]$token
    if ($result.LoginOk) {
      # The control plane uses an Authorization: Bearer token (returned once by
      # /api/v1/auth/login), not a cookie. The token stays in memory only.
      $me = Invoke-RestMethod -Uri ('http://127.0.0.1:' + $Port + '/api/v1/auth/me') -Method Get -Headers @{ Authorization = ('Bearer ' + $token) } -TimeoutSec 10 -ErrorAction Stop
      $result.MeOk = ($me.ok -eq $true)
    }
  } catch {
    $result.Error = $_.Exception.Message
  }
  return $result
}

function Wait-RhDockerHealthy {
  param([string]$ApiId, [string]$DbId, [int]$Port, [int]$TimeoutSeconds)
  $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
  while ((Get-Date) -lt $deadline) {
    $apiStatus = Get-RhDockerStatus -ContainerId $ApiId
    $apiHealth = Get-RhDockerHealth -ContainerId $ApiId
    $dbHealth = Get-RhDockerHealth -ContainerId $DbId
    $health = Get-RhHubHealth -Port $Port
    if (($apiStatus -eq 'running') -and ($apiHealth -eq 'healthy') -and ($dbHealth -eq 'healthy') -and $health.Ok) {
      return $true
    }
    Start-Sleep -Milliseconds 2000
  }
  return $false
}

if (-not $ProjectName) {
  $ProjectName = 'renamehub-dep014-' + (Get-RhTimestamp).ToLowerInvariant()
}
if ($ProjectName -notmatch '^renamehub-dep014-[a-z0-9][a-z0-9_-]*$') {
  Write-RhError ("ProjectName must match ^renamehub-dep014-[a-z0-9][a-z0-9_-]*$ (got '" + $ProjectName + "') so the test can never touch the real renamehub projects.")
  exit 2
}
$metadata['ProjectName'] = $ProjectName
if ($BindAddress -notmatch '^(127\.0\.0\.1|0\.0\.0\.0)$') {
  Write-RhError ("BindAddress must be 127.0.0.1 or 0.0.0.0 for this smoke test (got '" + $BindAddress + "').")
  exit 2
}
if ($ApiPort -lt 1 -or $ApiPort -gt 65535) {
  Write-RhError ("Invalid ApiPort " + $ApiPort + ".")
  exit 2
}
if (-not $dockerExe) {
  Write-RhError 'docker.exe was not found in PATH.'
  exit 2
}
if (-not (Invoke-DockerQuiet -DockerExe $dockerExe -Arguments @('info'))) {
  Write-RhError 'Docker engine is not running. Start Docker Desktop first.'
  exit 2
}
if (-not (Invoke-DockerQuiet -DockerExe $dockerExe -Arguments @('image', 'inspect', $ImageTag))) {
  Write-RhError ("Image was not found locally: " + $ImageTag + ". Build it first (for example: docker build -t " + $ImageTag + " ... services/control-plane).")
  exit 2
}
if (-not (Invoke-DockerQuiet -DockerExe $dockerExe -Arguments @('image', 'inspect', 'renamehub-postgres:16-alpine'))) {
  Write-RhError 'Image renamehub-postgres:16-alpine was not found locally. Run scripts/build-docker-bundle.ps1 (or docker tag) first.'
  exit 2
}
$existingListeners = @(Get-RhPortListener -Port $ApiPort)
if ($existingListeners.Count -gt 0) {
  Write-RhError ("Port " + $ApiPort + " is already in use: " + (($existingListeners | ForEach-Object { $_.ProcessName + ' pid=' + $_.ProcessId }) -join '; '))
  exit 2
}
$existingContainers = Invoke-DockerCapture -Arguments @('ps', '-a', '--filter', ('name=' + $ProjectName), '--format', '{{.Names}}')
if ($existingContainers.ExitCode -eq 0 -and $existingContainers.Text) {
  Write-RhError ("Containers already exist for project " + $ProjectName + ": " + $existingContainers.Text + ". Remove them or choose another -ProjectName.")
  exit 2
}
$m0Before = Invoke-DockerCapture -Arguments @('inspect', '--format', '{{.Name}} {{.State.Status}} {{if .State.Health}}{{.State.Health.Status}}{{end}}', 'renamehub-m0-db-1')
$metadata['ExistingM0DbBefore'] = $(if ($m0Before.ExitCode -eq 0) { $m0Before.Text } else { '(not present)' })
$metadata['ImageId'] = (Invoke-DockerCapture -Arguments @('image', 'inspect', '--format', '{{.Id}}', $ImageTag)).Text

Write-RhSection ('RenameHub Docker Compose smoke test: project=' + $ProjectName + ', port=' + $ApiPort + ', image=' + $ImageTag)
Write-RhInfo ('  Machine: ' + $environment.ComputerName + ' / ' + $environment.OsCaption + ' ' + $environment.OsVersion)
Write-RhInfo ('  Docker: ' + $dockerExe + ' image=' + $metadata['ImageId'])
Write-RhInfo ('  Existing m0 db: ' + $metadata['ExistingM0DbBefore'])

if ($DryRun) {
  Write-RhSection 'DRY RUN - no container, volume or file will be created'
  Write-RhInfo ('  Plan: render the compose template into build\docker-verify\' + $ProjectName + '\docker-compose.yml, run docker compose -p ' + $ProjectName + ' up -d, verify hardening/health/login/restart/persistence, then docker compose down -v unless -KeepRunning.')
  Write-RhInfo ('  Port ' + $ApiPort + ' is free; image ' + $ImageTag + ' and renamehub-postgres:16-alpine exist; no containers for project ' + $ProjectName + ' exist.')
  exit 0
}

$evidence = Resolve-RhEvidenceDirectory -RootName 'docker-verification' -Requested $EvidenceDir
$metadata['EvidenceDir'] = $evidence
Write-RhInfo ('  Evidence: ' + $evidence)

try {
  $workDir = Join-Path (Join-Path (Join-Path $repoRoot 'build') 'docker-verify') $ProjectName
  if (Test-Path -LiteralPath $workDir) {
    $resolvedWork = (Resolve-Path -LiteralPath $workDir).Path
    $resolvedRepo = (Resolve-Path -LiteralPath $repoRoot).Path
    if (-not $resolvedWork.StartsWith(($resolvedRepo.TrimEnd('\') + '\'), [System.StringComparison]::OrdinalIgnoreCase)) {
      throw ('Refusing to remove work directory outside the repository: ' + $resolvedWork)
    }
    Remove-Item -LiteralPath $resolvedWork -Recurse -Force
  }
  New-Item -ItemType Directory -Force -Path $workDir | Out-Null
  $templatePath = Join-Path $repoRoot 'packaging\docker\docker-compose.synology.template.yml'
  $template = [IO.File]::ReadAllText($templatePath, [Text.Encoding]::UTF8)
  $compose = $template.Replace('__RH_PROJECT_NAME__', $ProjectName).Replace('__RH_API_PORT__', [string]$ApiPort).Replace('__RH_API_BIND__', $BindAddress).Replace('__RH_ALLOW_SELF_REGISTRATION__', '0').Replace('__RH_DB_PASSWORD__', $dbPassword).Replace('__RH_BOOTSTRAP_ADMIN_PASSWORD__', $adminPassword).Replace('renamehub-control-plane:0.1.0', $ImageTag)
  $composePath = Join-Path $workDir 'docker-compose.yml'
  [IO.File]::WriteAllText($composePath, ($compose -replace "`r`n", "`n"), [Text.Encoding]::ASCII)
  Save-RhEvidenceText -Name 'compose.redacted.yml' -Content $compose

  Write-RhSection 'Starting isolated compose project'
  $up = Invoke-DockerCapture -Arguments @('compose', '-f', $composePath, '-p', $ProjectName, 'up', '-d')
  $projectStarted = $true
  Save-RhEvidenceText -Name 'compose-up.log' -Content ($up.Text + "`nEXIT=" + $up.ExitCode)
  Add-RhCheck -Checks $checks -Id 'COMPOSE-UP' -Area 'Compose' -Description 'docker compose up -d succeeded' -Status $(if ($up.ExitCode -eq 0) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $up.ExitCode + ' project=' + $ProjectName + ' port=' + $ApiPort)
  if ($up.ExitCode -ne 0) {
    throw ('docker compose up failed: ' + $up.Text)
  }

  $apiContainerId = Get-RhComposeContainerId -Service 'api'
  $dbContainerId = Get-RhComposeContainerId -Service 'db'
  if (-not $apiContainerId -or -not $dbContainerId) {
    throw 'Could not resolve api/db container IDs from docker compose ps.'
  }
  $data['ApiContainer'] = $apiContainerId
  $data['DbContainer'] = $dbContainerId
  Add-RhCheck -Checks $checks -Id 'CONTAINERS' -Area 'Compose' -Description 'api and db containers were created' -Status 'PASS' -Detail ('api=' + $apiContainerId + ' db=' + $dbContainerId)

  $ready = Wait-RhDockerHealthy -ApiId $apiContainerId -DbId $dbContainerId -Port $ApiPort -TimeoutSeconds $TimeoutSeconds
  Add-RhCheck -Checks $checks -Id 'HEALTH-READY' -Area 'Health' -Description 'API, database and container health checks become healthy within the timeout' -Status $(if ($ready) { 'PASS' } else { 'FAIL' }) -Detail ('timeout=' + $TimeoutSeconds + 's apiHealth=' + (Get-RhDockerHealth -ContainerId $apiContainerId) + ' dbHealth=' + (Get-RhDockerHealth -ContainerId $dbContainerId))

  $health = Get-RhHubHealth -Port $ApiPort
  $healthJson = $null
  try { $healthJson = $health.Body | ConvertFrom-Json } catch { $healthJson = $null }
  $healthOk = ($health.Ok -eq $true)
  $healthVersion = ''
  $healthBuild = ''
  $registrationEnabled = $null
  if ($healthJson -and $healthJson.data) {
    $healthVersion = [string]$healthJson.data.version
    $healthBuild = [string]$healthJson.data.build_id
    $registrationEnabled = $healthJson.data.registration_enabled
  }
  Save-RhEvidenceText -Name 'api-health.json' -Content $health.Body
  Add-RhCheck -Checks $checks -Id 'API-HEALTH' -Area 'Health' -Description 'GET /api/v1/health returns ok=true' -Status $(if ($healthOk) { 'PASS' } else { 'FAIL' }) -Detail ('url=' + $health.Url + ' version=' + $healthVersion + ' build=' + $healthBuild + ' error=' + $health.Error)
  Add-RhCheck -Checks $checks -Id 'API-VERSION' -Area 'Version' -Description 'API version matches the repository VERSION' -Status $(if ($healthVersion -eq $expectedVersion) { 'PASS' } else { 'FAIL' }) -Detail ('expected=' + $expectedVersion + ' actual=' + $healthVersion + ' build=' + $healthBuild)
  Add-RhCheck -Checks $checks -Id 'SELF-REGISTRATION-OFF' -Area 'Security' -Description 'Health reports registration_enabled=false' -Status $(if ($registrationEnabled -eq $false) { 'PASS' } else { 'FAIL' }) -Detail ('registration_enabled=' + [string]$registrationEnabled)
  $data['Health'] = [pscustomobject]@{ Version = $healthVersion; BuildId = $healthBuild; RegistrationEnabled = $registrationEnabled }

  $apiInspect = Get-RhContainerInspect -ContainerId $apiContainerId
  $dbInspect = Get-RhContainerInspect -ContainerId $dbContainerId
  if ($apiInspect) {
    $apiEnv = @($apiInspect.Config.Env)
    $filteredEnv = @($apiEnv | Where-Object { $_ -match '^RH_(HTTP_ADDR|WEB_ROOT|BACKUP_DIR|BOOTSTRAP_ADMIN_NAME|BOOTSTRAP_ADMIN_DISPLAY|SESSION_TTL_HOURS|ALLOW_SELF_REGISTRATION|LOGIN_MAX_FAILURES|LOGIN_LOCK_MINUTES|AGENT_REGISTRATION_TTL_HOURS)=' })
    $apiEvidence = [pscustomobject]@{
      Name = $apiInspect.Name
      Image = $apiInspect.Image
      User = $apiInspect.Config.User
      ReadonlyRootfs = $apiInspect.HostConfig.ReadonlyRootfs
      CapDrop = @($apiInspect.HostConfig.CapDrop)
      SecurityOpt = @($apiInspect.HostConfig.SecurityOpt)
      RestartPolicy = $apiInspect.HostConfig.RestartPolicy
      Memory = $apiInspect.HostConfig.Memory
      NanoCpus = $apiInspect.HostConfig.NanoCpus
      LogConfig = $apiInspect.HostConfig.LogConfig
      Tmpfs = $apiInspect.HostConfig.Tmpfs
      PortBindings = $apiInspect.HostConfig.PortBindings
      Health = $(if ($apiInspect.State.Health) { $apiInspect.State.Health.Status } else { '' })
      FilteredEnv = $filteredEnv
    }
    Save-RhJsonFile -Path (Join-Path $evidence 'inspect-api.redacted.json') -Value $apiEvidence
    $userOk = ($apiInspect.Config.User -eq '10001:10001') -or ($apiInspect.Config.User -eq '10001')
    Add-RhCheck -Checks $checks -Id 'API-NONROOT' -Area 'Hardening' -Description 'api container runs as non-root uid 10001' -Status $(if ($userOk) { 'PASS' } else { 'FAIL' }) -Detail ('User=' + $apiInspect.Config.User)
    Add-RhCheck -Checks $checks -Id 'API-READONLY-ROOTFS' -Area 'Hardening' -Description 'api container root filesystem is read-only' -Status $(if ($apiInspect.HostConfig.ReadonlyRootfs -eq $true) { 'PASS' } else { 'FAIL' }) -Detail ('ReadonlyRootfs=' + $apiInspect.HostConfig.ReadonlyRootfs)
    $capDropAll = (@($apiInspect.HostConfig.CapDrop) -contains 'ALL')
    Add-RhCheck -Checks $checks -Id 'API-CAP-DROP' -Area 'Hardening' -Description 'api container drops all Linux capabilities' -Status $(if ($capDropAll) { 'PASS' } else { 'FAIL' }) -Detail ('CapDrop=' + (@($apiInspect.HostConfig.CapDrop) -join ','))
    $noNewPriv = (@($apiInspect.HostConfig.SecurityOpt) -contains 'no-new-privileges:true')
    Add-RhCheck -Checks $checks -Id 'API-NO-NEW-PRIVILEGES' -Area 'Hardening' -Description 'api container sets no-new-privileges:true' -Status $(if ($noNewPriv) { 'PASS' } else { 'FAIL' }) -Detail ('SecurityOpt=' + (@($apiInspect.HostConfig.SecurityOpt) -join ','))
    Add-RhCheck -Checks $checks -Id 'API-RESTART-POLICY' -Area 'Hardening' -Description 'api container restart policy is unless-stopped' -Status $(if ($apiInspect.HostConfig.RestartPolicy.Name -eq 'unless-stopped') { 'PASS' } else { 'FAIL' }) -Detail ('RestartPolicy=' + $apiInspect.HostConfig.RestartPolicy.Name)
    $memOk = ($apiInspect.HostConfig.Memory -eq 536870912)
    $cpuOk = ($apiInspect.HostConfig.NanoCpus -eq 1000000000)
    Add-RhCheck -Checks $checks -Id 'API-RESOURCE-LIMITS' -Area 'Hardening' -Description 'api container has 512 MiB memory and 1.0 CPU limits' -Status $(if ($memOk -and $cpuOk) { 'PASS' } else { 'FAIL' }) -Detail ('Memory=' + $apiInspect.HostConfig.Memory + ' NanoCpus=' + $apiInspect.HostConfig.NanoCpus)
    $logOk = ($apiInspect.HostConfig.LogConfig.Type -eq 'json-file') -and ($apiInspect.HostConfig.LogConfig.Config.'max-size' -eq '10m') -and ($apiInspect.HostConfig.LogConfig.Config.'max-file' -eq '3')
    Add-RhCheck -Checks $checks -Id 'API-LOG-ROTATION' -Area 'Hardening' -Description 'api container rotates json-file logs (10m x 3)' -Status $(if ($logOk) { 'PASS' } else { 'FAIL' }) -Detail ('Type=' + $apiInspect.HostConfig.LogConfig.Type + ' max-size=' + $apiInspect.HostConfig.LogConfig.Config.'max-size' + ' max-file=' + $apiInspect.HostConfig.LogConfig.Config.'max-file')
    $selfRegEnvOk = (@($filteredEnv) -contains 'RH_ALLOW_SELF_REGISTRATION=0')
    $backupEnvOk = (@($filteredEnv) -contains 'RH_BACKUP_DIR=/app/backups')
    $lockEnvOk = (@($filteredEnv) -contains 'RH_LOGIN_MAX_FAILURES=5') -and (@($filteredEnv) -contains 'RH_LOGIN_LOCK_MINUTES=15')
    Add-RhCheck -Checks $checks -Id 'API-ENV' -Area 'Hardening' -Description 'api env sets self-registration OFF, login lockout and backup directory' -Status $(if ($selfRegEnvOk -and $backupEnvOk -and $lockEnvOk) { 'PASS' } else { 'FAIL' }) -Detail (($filteredEnv) -join '; ')
  } else {
    Add-RhCheck -Checks $checks -Id 'API-INSPECT' -Area 'Hardening' -Description 'api container could be inspected' -Status 'FAIL' -Detail 'docker inspect returned no data'
  }
  if ($dbInspect) {
    $dbEvidence = [pscustomobject]@{
      Name = $dbInspect.Name
      Image = $dbInspect.Image
      RestartPolicy = $dbInspect.HostConfig.RestartPolicy
      Memory = $dbInspect.HostConfig.Memory
      NanoCpus = $dbInspect.HostConfig.NanoCpus
      LogConfig = $dbInspect.HostConfig.LogConfig
      SecurityOpt = @($dbInspect.HostConfig.SecurityOpt)
      PortBindings = $dbInspect.HostConfig.PortBindings
      Health = $(if ($dbInspect.State.Health) { $dbInspect.State.Health.Status } else { '' })
    }
    Save-RhJsonFile -Path (Join-Path $evidence 'inspect-db.redacted.json') -Value $dbEvidence
    Add-RhCheck -Checks $checks -Id 'DB-RESTART-POLICY' -Area 'Hardening' -Description 'db container restart policy is unless-stopped' -Status $(if ($dbInspect.HostConfig.RestartPolicy.Name -eq 'unless-stopped') { 'PASS' } else { 'FAIL' }) -Detail ('RestartPolicy=' + $dbInspect.HostConfig.RestartPolicy.Name)
    Add-RhCheck -Checks $checks -Id 'DB-RESOURCE-LIMITS' -Area 'Hardening' -Description 'db container has 1 GiB memory and 2.0 CPU limits' -Status $(if (($dbInspect.HostConfig.Memory -eq 1073741824) -and ($dbInspect.HostConfig.NanoCpus -eq 2000000000)) { 'PASS' } else { 'FAIL' }) -Detail ('Memory=' + $dbInspect.HostConfig.Memory + ' NanoCpus=' + $dbInspect.HostConfig.NanoCpus)
    Add-RhCheck -Checks $checks -Id 'DB-LOG-ROTATION' -Area 'Hardening' -Description 'db container rotates json-file logs (10m x 3)' -Status $(if (($dbInspect.HostConfig.LogConfig.Type -eq 'json-file') -and ($dbInspect.HostConfig.LogConfig.Config.'max-size' -eq '10m') -and ($dbInspect.HostConfig.LogConfig.Config.'max-file' -eq '3')) { 'PASS' } else { 'FAIL' }) -Detail ('Type=' + $dbInspect.HostConfig.LogConfig.Type + ' max-size=' + $dbInspect.HostConfig.LogConfig.Config.'max-size')
    Add-RhCheck -Checks $checks -Id 'DB-NO-NEW-PRIVILEGES' -Area 'Hardening' -Description 'db container sets no-new-privileges:true' -Status $(if (@($dbInspect.HostConfig.SecurityOpt) -contains 'no-new-privileges:true') { 'PASS' } else { 'FAIL' }) -Detail ('SecurityOpt=' + (@($dbInspect.HostConfig.SecurityOpt) -join ','))
  } else {
    Add-RhCheck -Checks $checks -Id 'DB-INSPECT' -Area 'Hardening' -Description 'db container could be inspected' -Status 'FAIL' -Detail 'docker inspect returned no data'
  }

  # Port exposure: only api is published, on the requested bind address.
  $apiPortResult = Invoke-DockerCapture -Arguments @('port', $apiContainerId)
  $dbPortResult = Invoke-DockerCapture -Arguments @('port', $dbContainerId)
  Save-RhEvidenceText -Name 'docker-port.txt' -Content ("api:`n" + $apiPortResult.Text + "`n`ndb:`n" + $dbPortResult.Text)
  $portOk = ($apiPortResult.Text -match ('8080/tcp\s*->\s*' + [regex]::Escape($BindAddress + ':' + $ApiPort))) -and (-not $dbPortResult.Text.Trim())
  Add-RhCheck -Checks $checks -Id 'PORT-EXPOSURE' -Area 'Network' -Description 'only the API port is published, on the requested bind address; PostgreSQL is not published' -Status $(if ($portOk) { 'PASS' } else { 'FAIL' }) -Detail ('api=' + ($apiPortResult.Text -replace "`r?`n", ' ') + ' db=' + ($dbPortResult.Text -replace "`r?`n", ' '))

  # In-container probes.
  $uidResult = Invoke-DockerCapture -Arguments @('exec', $apiContainerId, 'id', '-u')
  Add-RhCheck -Checks $checks -Id 'EXEC-UID' -Area 'Hardening' -Description 'process inside the api container runs as uid 10001' -Status $(if ($uidResult.Text.Trim() -eq '10001') { 'PASS' } else { 'FAIL' }) -Detail ('id -u=' + $uidResult.Text.Trim())
  $backupProbe = 'verify-' + (Get-RhTimestamp)
  $backupWrite = Invoke-DockerCapture -Arguments @('exec', $apiContainerId, 'sh', '-c', ('touch /app/backups/' + $backupProbe + ' && ls -l /app/backups/' + $backupProbe))
  [void](Invoke-DockerCapture -Arguments @('exec', $apiContainerId, 'sh', '-c', ('rm -f /app/backups/' + $backupProbe)))
  Add-RhCheck -Checks $checks -Id 'BACKUP-VOLUME-WRITABLE' -Area 'Hardening' -Description '/app/backups is writable by the non-root api user' -Status $(if ($backupWrite.ExitCode -eq 0) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $backupWrite.ExitCode + ' ' + ($backupWrite.Text -replace "`r?`n", ' '))
  $readonlyProbe = Invoke-DockerCapture -Arguments @('exec', $apiContainerId, 'sh', '-c', 'touch /app/readonly-probe')
  Add-RhCheck -Checks $checks -Id 'ROOTFS-READONLY-PROBE' -Area 'Hardening' -Description 'writing to /app fails because the root filesystem is read-only' -Status $(if ($readonlyProbe.ExitCode -ne 0) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $readonlyProbe.ExitCode)
  $tmpProbe = Invoke-DockerCapture -Arguments @('exec', $apiContainerId, 'sh', '-c', 'touch /tmp/verify-probe && rm -f /tmp/verify-probe')
  Add-RhCheck -Checks $checks -Id 'TMP-WRITABLE' -Area 'Hardening' -Description '/tmp tmpfs is writable' -Status $(if ($tmpProbe.ExitCode -eq 0) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $tmpProbe.ExitCode)
  $binaryVersion = Invoke-DockerCapture -Arguments @('exec', $apiContainerId, '/app/rh-server', '-version')
  Add-RhCheck -Checks $checks -Id 'BINARY-VERSION' -Area 'Version' -Description 'rh-server -version reports the expected version and build id' -Status $(if (($binaryVersion.ExitCode -eq 0) -and ($binaryVersion.Text -match [regex]::Escape($expectedVersion))) { 'PASS' } else { 'FAIL' }) -Detail ($binaryVersion.Text -replace "`r?`n", ' ')

  # Authentication and self-registration.
  $login1 = Test-RhDockerLogin -Port $ApiPort -AdminPassword $adminPassword
  Add-RhCheck -Checks $checks -Id 'ADMIN-LOGIN' -Area 'Auth' -Description 'bootstrap admin can log in and /api/v1/auth/me succeeds' -Status $(if ($login1.LoginOk -and $login1.MeOk) { 'PASS' } else { 'FAIL' }) -Detail ('login=' + $login1.LoginOk + ' me=' + $login1.MeOk + ' error=' + $login1.Error)
  $registerStatus = 0
  $registerBody = ''
  try {
    $registerPayload = @{ name = 'verify-selfreg'; pass = 'Verify-Only-Not-A-Real-Credential-123' } | ConvertTo-Json -Compress
    $registerResponse = Invoke-WebRequest -Uri ('http://127.0.0.1:' + $ApiPort + '/api/v1/auth/register') -Method Post -ContentType 'application/json' -Body $registerPayload -UseBasicParsing -TimeoutSec 10 -ErrorAction Stop
    $registerStatus = [int]$registerResponse.StatusCode
    $registerBody = [string]$registerResponse.Content
  } catch {
    if ($_.Exception.Response) {
      try { $registerStatus = [int]$_.Exception.Response.StatusCode.value__ } catch { $registerStatus = -1 }
    } else {
      $registerStatus = -1
    }
    $registerBody = $_.Exception.Message
  }
  Add-RhCheck -Checks $checks -Id 'SELF-REGISTRATION-REJECTED' -Area 'Security' -Description 'POST /api/v1/auth/register is rejected while self-registration is disabled' -Status $(if (($registerStatus -ge 400) -and ($registerStatus -lt 500)) { 'PASS' } else { 'FAIL' }) -Detail ('httpStatus=' + $registerStatus)

  # Auto-restart after the API process terminates (restart: unless-stopped).
  # On this Docker engine `docker kill` is treated like a manual stop and does
  # not trigger the restart policy; sending SIGTERM to PID 1 from inside the
  # container exercises the same restart-policy path as a process crash.
  $startedBefore = (Invoke-DockerCapture -Arguments @('inspect', '--format', '{{.State.StartedAt}}', $apiContainerId)).Text.Trim()
  $restartsBefore = [int]((Invoke-DockerCapture -Arguments @('inspect', '--format', '{{.RestartCount}}', $apiContainerId)).Text.Trim())
  $terminate = Invoke-DockerCapture -Arguments @('exec', $apiContainerId, 'sh', '-c', 'kill -TERM 1')
  $restartOk = $false
  $restartsAfter = $restartsBefore
  if ($terminate.ExitCode -eq 0) {
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
      $apiStatus = Get-RhDockerStatus -ContainerId $apiContainerId
      $apiHealth = Get-RhDockerHealth -ContainerId $apiContainerId
      $restartsAfter = [int]((Invoke-DockerCapture -Arguments @('inspect', '--format', '{{.RestartCount}}', $apiContainerId)).Text.Trim())
      if (($apiStatus -eq 'running') -and ($apiHealth -eq 'healthy') -and ($restartsAfter -gt $restartsBefore)) {
        $restartOk = $true
        break
      }
      Start-Sleep -Milliseconds 2000
    }
  }
  $startedAfter = (Invoke-DockerCapture -Arguments @('inspect', '--format', '{{.State.StartedAt}}', $apiContainerId)).Text.Trim()
  $healthAfterKill = Get-RhHubHealth -Port $ApiPort
  Add-RhCheck -Checks $checks -Id 'AUTO-RESTART' -Area 'Daemon' -Description 'api process is automatically restarted and becomes healthy after SIGTERM (restart: unless-stopped)' -Status $(if ($restartOk -and $healthAfterKill.Ok) { 'PASS' } else { 'FAIL' }) -Detail ('termExit=' + $terminate.ExitCode + ' restartsBefore=' + $restartsBefore + ' restartsAfter=' + $restartsAfter + ' startedBefore=' + $startedBefore + ' startedAfter=' + $startedAfter + ' healthOk=' + $healthAfterKill.Ok)

  # Graceful DB restart; the API must reconnect and the admin account must persist.
  Write-RhSection 'Restarting database container and re-checking login'
  $dbRestart = Invoke-DockerCapture -Arguments @('compose', '-f', $composePath, '-p', $ProjectName, 'restart', 'db')
  Save-RhEvidenceText -Name 'db-restart.log' -Content ($dbRestart.Text + "`nEXIT=" + $dbRestart.ExitCode)
  $dbRecovered = $false
  $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
  while ((Get-Date) -lt $deadline) {
    $dbHealth = Get-RhDockerHealth -ContainerId $dbContainerId
    $health = Get-RhHubHealth -Port $ApiPort
    if (($dbHealth -eq 'healthy') -and $health.Ok) {
      $dbRecovered = $true
      break
    }
    Start-Sleep -Milliseconds 2000
  }
  Add-RhCheck -Checks $checks -Id 'DB-RESTART-RECOVERY' -Area 'Daemon' -Description 'API recovers after the database container is restarted' -Status $(if ($dbRecovered) { 'PASS' } else { 'FAIL' }) -Detail ('dbRestartExit=' + $dbRestart.ExitCode + ' dbHealth=' + (Get-RhDockerHealth -ContainerId $dbContainerId))
  $login2 = Test-RhDockerLogin -Port $ApiPort -AdminPassword $adminPassword
  Add-RhCheck -Checks $checks -Id 'PERSISTENCE-LOGIN' -Area 'Data' -Description 'bootstrap admin still logs in after API and database restarts (volume persistence)' -Status $(if ($login2.LoginOk -and $login2.MeOk) { 'PASS' } else { 'FAIL' }) -Detail ('login=' + $login2.LoginOk + ' me=' + $login2.MeOk + ' error=' + $login2.Error)

  # Existing m0 db must be untouched.
  $m0After = Invoke-DockerCapture -Arguments @('inspect', '--format', '{{.Name}} {{.State.Status}} {{if .State.Health}}{{.State.Health.Status}}{{end}}', 'renamehub-m0-db-1')
  $m0AfterText = $(if ($m0After.ExitCode -eq 0) { $m0After.Text } else { '(not present)' })
  $metadata['ExistingM0DbAfter'] = $m0AfterText
  Add-RhCheck -Checks $checks -Id 'EXISTING-M0-UNTOUCHED' -Area 'Safety' -Description 'existing renamehub-m0-db-1 container state is unchanged' -Status $(if ($m0AfterText -eq $metadata['ExistingM0DbBefore']) { 'PASS' } else { 'FAIL' }) -Detail ('before=' + $metadata['ExistingM0DbBefore'] + ' after=' + $m0AfterText)

  # Logs (redacted) for evidence.
  $apiLogs = Invoke-DockerCapture -Arguments @('logs', '--tail', '80', $apiContainerId)
  $dbLogs = Invoke-DockerCapture -Arguments @('logs', '--tail', '80', $dbContainerId)
  Save-RhEvidenceText -Name 'api.log' -Content ($apiLogs.Text + "`n" + $dbLogs.Text)
} catch {
  $message = $_.Exception.Message
  Write-RhError $message
  Add-RhCheck -Checks $checks -Id 'RUN-ERROR' -Area 'Run' -Description 'Smoke run completed without an unexpected error' -Status 'FAIL' -Detail $message
  $notes.Add('The run stopped with an error: ' + $message)
} finally {
  if ($projectStarted -and -not $KeepRunning) {
    Write-RhSection 'Cleaning up isolated compose project (down -v)'
    $down = Invoke-DockerCapture -Arguments @('compose', '-f', $composePath, '-p', $ProjectName, 'down', '-v', '--remove-orphans')
    if ($evidence) {
      Save-RhEvidenceText -Name 'compose-down.log' -Content ($down.Text + "`nEXIT=" + $down.ExitCode)
    }
    Add-RhCheck -Checks $checks -Id 'CLEANUP-DOWN' -Area 'Cleanup' -Description 'docker compose down -v removes the isolated containers and volumes' -Status $(if ($down.ExitCode -eq 0) { 'PASS' } else { 'FAIL' }) -Detail ('exit=' + $down.ExitCode)
    $leftContainers = Invoke-DockerCapture -Arguments @('ps', '-a', '--filter', ('name=' + $ProjectName), '--format', '{{.Names}}')
    $leftVolumes = Invoke-DockerCapture -Arguments @('volume', 'ls', '--filter', ('name=' + $ProjectName), '--format', '{{.Name}}')
    $clean = (-not $leftContainers.Text.Trim()) -and (-not $leftVolumes.Text.Trim())
    Add-RhCheck -Checks $checks -Id 'CLEANUP-VERIFIED' -Area 'Cleanup' -Description 'No containers or volumes remain for the isolated project' -Status $(if ($clean) { 'PASS' } else { 'FAIL' }) -Detail ('containers=' + $leftContainers.Text.Trim() + ' volumes=' + $leftVolumes.Text.Trim())
    if ($workDir -and (Test-Path -LiteralPath $workDir)) {
      try {
        $resolvedWork = (Resolve-Path -LiteralPath $workDir).Path
        $resolvedRepo = (Resolve-Path -LiteralPath $repoRoot).Path
        if ($resolvedWork.StartsWith(($resolvedRepo.TrimEnd('\') + '\'), [System.StringComparison]::OrdinalIgnoreCase)) {
          Remove-Item -LiteralPath $resolvedWork -Recurse -Force
        }
      } catch {
      }
    }
  } elseif ($projectStarted -and $KeepRunning) {
    Add-RhCheck -Checks $checks -Id 'KEEP-RUNNING' -Area 'Cleanup' -Description 'Isolated project left running for manual inspection (-KeepRunning)' -Status 'INFO' -Detail ('project=' + $ProjectName + ' compose=' + $composePath + ' port=' + $ApiPort)
    $notes.Add('-KeepRunning was set: containers/volumes for project ' + $ProjectName + ' were left running. Remove them with: docker compose -f "' + $composePath + '" -p ' + $ProjectName + ' down -v')
  }
  $counts = Get-RhCheckCounts -Checks $checks
  if ($counts.FAIL -gt 0) {
    $hasFailure = $true
  }
  if ($evidence) {
    $notesList = @($notes)
    $notesList += 'This smoke test used an isolated Compose project (' + $ProjectName + '), an isolated port (' + $ApiPort + ') and isolated named volumes; the real renamehub / renamehub-m0 projects and the renamehub-m0-db-1 container were not modified.'
    $notesList += 'Rendered compose files and Docker inspect output contain generated passwords and are redacted before being written to evidence; credentials are never printed or saved.'
    $notesList += 'The local Docker engine and Compose v2 were used; Synology DSM Container Manager was not exercised in this run.'
    $notesList += 'This evidence is a local development verification artifact; it is not an AcceptanceHub signature or a substitute for independent acceptance.'
    $summaryPath = Join-Path $evidence 'summary.md'
    $resultPath = Join-Path $evidence 'result.json'
    Write-RhSummaryMarkdown -Path $summaryPath -Title 'RenameHub Docker Compose smoke test (DEP-014)' -Environment $environment -Checks $checks -Notes $notesList -Metadata $metadata
    Save-RhResultJson -Path $resultPath -Title 'RenameHub Docker Compose smoke test (DEP-014)' -Mode 'DockerComposeSmoke' -Environment $environment -Checks $checks -Data $data -Notes $notesList
    Write-RhSection 'Result'
    Write-RhInfo ('  Overall : ' + $(if ($hasFailure) { 'FAIL' } else { 'PASS' }) + ' (' + $counts.PASS + ' PASS / ' + $counts.FAIL + ' FAIL / ' + $counts.WARN + ' WARN / ' + $counts.SKIP + ' SKIP / ' + $counts.INFO + ' INFO)')
    Write-RhInfo ('  Evidence: ' + $evidence)
    Write-RhInfo ('  Summary : ' + $summaryPath)
    Write-RhInfo ('  Result  : ' + $resultPath)
    foreach ($check in $checks) {
      if ($check.Status -eq 'FAIL') {
        Write-RhError ('  ' + $check.Id + ': ' + $check.Description + ' - ' + $check.Detail)
      }
    }
  }
}

if ($hasFailure) {
  exit 1
}
exit $exitCode
