#requires -Version 5.1
<#
.SYNOPSIS
  Code-signing readiness helper for RenameHub Windows packages (DEP-012 / SEC-004).

.DESCRIPTION
  Local-only Authenticode signing, verification and test-certificate workflow for
  RenameHub Windows artifacts (.exe / .msi / .dll). It uses the Windows SDK
  signtool.exe and never accesses the network except for the optional RFC 3161
  timestamp server (default: http://timestamp.digicert.com).

  IMPORTANT:
    * The repository currently has NO formal code-signing certificate. This
      script NEVER pretends that a self-signed certificate is a release
      signature. Everything produced with the test certificate is clearly
      labelled "TEST CERTIFICATE - NOT A RELEASE SIGNATURE" and recorded as
      test_only=true, release_signature=false.
    * By default the script NEVER modifies artifacts/win. It signs COPIES under
      build/signing/... (or -OutputDir) and writes evidence under
      artifacts/release/signing-verification/<timestamp>/.
    * In-place signing of artifacts/win requires BOTH -InPlace and
      -AllowFormalArtifactOverwrite and is only intended for the release
      manager after a real certificate has been provided. SHA256SUMS.txt and
      release-manifest.json must then be regenerated.

  Actions:
    NewTestCert       Create a self-signed code-signing test certificate in
                      Cert:\CurrentUser\My (private key never exported) and
                      export only the public .cer into the evidence folder.
    Sign              Sign copies of the selected files with -CertificateThumbprint
                      or -PfxPath; timestamp and verify each file.
    Verify            Verify existing signatures (signtool + Authenticode).
    TestFlow          End-to-end workflow validation: create a test certificate,
                      sign COPIES of the current 0.1.0 packages/components,
                      verify them (optionally with the test certificate
                      temporarily trusted in LocalMachine\Root, then removed),
                      prove the original artifacts/win files are unchanged, write
                      evidence and clean up the test certificate.
    CleanupTestCert   Remove test certificates created by this script (subject
                      contains "RenameHub TEST ONLY"). Other certificates such as
                      "CN=RenameHub" are never touched.
    ListTestCerts     List test certificates currently in Cert:\CurrentUser\My.

.PARAMETER Action
  NewTestCert | Sign | Verify | TestFlow | CleanupTestCert | ListTestCerts
  (default: TestFlow).

.PARAMETER Files
  Explicit files to sign/verify (absolute or relative to the repository root).
  When omitted, the default set is used: the three signable 0.1.0 packages under
  artifacts/win plus first-party binaries when present.

.PARAMETER SourceDir
  Directory used to resolve default package file names (default: artifacts/win).

.PARAMETER OutputDir
  Destination directory for signed copies. Default:
  build/signing/<timestamp>/signed. Must stay inside the repository. Writing into
  artifacts/win is refused unless -InPlace and -AllowFormalArtifactOverwrite.

.PARAMETER CertificateThumbprint
  Thumbprint of a code-signing certificate in Cert:\CurrentUser\My (or
  Cert:\LocalMachine\My) whose private key is available.

.PARAMETER PfxPath / PfxPassword
  Alternative certificate source. The PFX password is never written to evidence.
  Prefer the certificate store; use a secure prompt to obtain the password.

.PARAMETER TestCertificate
  Explicitly declare that the signing certificate is a TEST certificate. The
  resulting signatures are labelled test-only in every output.

.PARAMETER TimestampUrl
  RFC 3161 timestamp server (default: http://timestamp.digicert.com). Use
  -NoTimestamp to sign without a timestamp (recorded as timestamped=false; not
  acceptable for a formal release).

.PARAMETER NoTimestamp
  Do not request a timestamp.

.PARAMETER AllowNoTimestampFallback
  If timestamped signing fails (for example no network), retry without a
  timestamp and record the failure. Never used for a formal release.

.PARAMETER NoTrustStore
  TestFlow only: do not temporarily add the test certificate to
  LocalMachine\Root. Verification then reports the expected untrusted-chain
  result (UnknownError) instead of Valid.

.PARAMETER KeepTestCert
  TestFlow only: keep the test certificate in Cert:\CurrentUser\My after the run
  (for manual inspection). Default: remove it.

.PARAMETER CleanupSignedCopies
  Delete the signed copies under build/signing/<timestamp>/ after verification.
  Default: keep them under build/ (ignored by git) for lead inspection.

.PARAMETER InPlace
  Sign the source files in place. Requires -AllowFormalArtifactOverwrite; only
  for the release manager after a real certificate is provided.

.PARAMETER AllowFormalArtifactOverwrite
  Explicit opt-in required together with -InPlace to modify artifacts/win.

.PARAMETER ConfirmReleaseSigning
  Explicitly mark a non-test signature as intended for release. Without this
  switch the record keeps release_signature=false even for a real certificate.

.PARAMETER EvidenceDir
  Evidence directory (default:
  artifacts/release/signing-verification/<timestamp>). Must be inside the repo.

.EXAMPLE
  # Workflow validation with a self-signed TEST certificate (recommended here)
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action TestFlow

.EXAMPLE
  # Sign copies with a real certificate from the certificate store
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action Sign -CertificateThumbprint <thumb> -ConfirmReleaseSigning

.EXAMPLE
  # Verify signatures on a directory of signed copies
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action Verify -Files .\build\signing\<ts>\signed\*

.EXAMPLE
  # Remove test certificates created by this script
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action CleanupTestCert -AllTestCerts

.NOTES
  ASCII-only so Windows PowerShell 5.1 reads it consistently on any code page.
  This is a local development readiness tool, not a release signature and not an
  AcceptanceHub verification. See packaging/windows/SIGNING.md.
#>
[CmdletBinding()]
param(
  [ValidateSet('NewTestCert', 'Sign', 'Verify', 'TestFlow', 'CleanupTestCert', 'ListTestCerts')]
  [string]$Action = 'TestFlow',
  [string[]]$Files = @(),
  [string]$SourceDir = 'artifacts/win',
  [string]$OutputDir = '',
  [string]$CertificateThumbprint = '',
  [string]$PfxPath = '',
  [string]$PfxPassword = '',
  [switch]$TestCertificate,
  [string]$TimestampUrl = 'http://timestamp.digicert.com',
  [switch]$NoTimestamp,
  [switch]$AllowNoTimestampFallback,
  [switch]$NoTrustStore,
  [switch]$KeepTestCert,
  [switch]$CleanupSignedCopies,
  [switch]$InPlace,
  [switch]$AllowFormalArtifactOverwrite,
  [switch]$ConfirmReleaseSigning,
  [string]$EvidenceDir = '',
  [string]$SignToolPath = '',
  [switch]$AllTestCerts
)

$ErrorActionPreference = 'Stop'

$script:TestSubjectPrefix = 'CN=RenameHub TEST ONLY'
$script:TestSubject = 'CN=RenameHub TEST ONLY - NOT FOR RELEASE (self-signed)'
$script:TestFriendlyName = 'RenameHub Test Signing Cert (DO NOT SHIP)'

function Get-RepoRoot {
  return (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
}

function Write-Section {
  param([string]$Message)
  Write-Host ''
  Write-Host ('== ' + $Message + ' ==') -ForegroundColor Cyan
}

function Write-Info {
  param([string]$Message)
  Write-Host $Message
}

function Write-WarnLine {
  param([string]$Message)
  Write-Host ('WARN: ' + $Message) -ForegroundColor Yellow
}

function Write-ErrorLine {
  param([string]$Message)
  Write-Host ('ERROR: ' + $Message) -ForegroundColor Red
}

function Test-Administrator {
  $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
  $principal = New-Object Security.Principal.WindowsPrincipal($identity)
  return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-Sha256Lower {
  param([string]$Path)
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $null }
  return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Get-RelativePathSafe {
  param([string]$RepoRoot, [string]$FullPath)
  $repoFull = [IO.Path]::GetFullPath($RepoRoot).TrimEnd('\') + '\'
  $full = [IO.Path]::GetFullPath($FullPath)
  if ($full.StartsWith($repoFull, [System.StringComparison]::OrdinalIgnoreCase)) {
    return $full.Substring($repoFull.Length).Replace('\', '/')
  }
  return $full
}

function Get-Timestamp {
  return (Get-Date -Format 'yyyyMMdd-HHmmss')
}

function Resolve-InRepoPath {
  param([string]$RepoRoot, [string]$PathValue)
  if (-not $PathValue) { return '' }
  if ([IO.Path]::IsPathRooted($PathValue)) { return [IO.Path]::GetFullPath($PathValue) }
  return [IO.Path]::GetFullPath((Join-Path $RepoRoot $PathValue))
}

function Assert-InRepo {
  param([string]$RepoRoot, [string]$FullPath, [string]$Label)
  $repoFull = [IO.Path]::GetFullPath($RepoRoot).TrimEnd('\') + '\'
  $full = [IO.Path]::GetFullPath($FullPath)
  if (-not $full.StartsWith($repoFull, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw ($Label + ' must stay inside the repository: ' + $full)
  }
  return $full
}

function Resolve-EvidenceDir {
  param([string]$RepoRoot, [string]$Requested)
  $default = Join-Path $RepoRoot ('artifacts\release\signing-verification\' + (Get-Timestamp))
  $full = if ($Requested) { Resolve-InRepoPath -RepoRoot $RepoRoot -PathValue $Requested } else { $default }
  $full = Assert-InRepo -RepoRoot $RepoRoot -FullPath $full -Label 'EvidenceDir'
  if (-not (Test-Path -LiteralPath $full -PathType Container)) { New-Item -ItemType Directory -Force -Path $full | Out-Null }
  return $full
}

function Find-SignTool {
  param([string]$Requested)
  if ($Requested) {
    if (-not (Test-Path -LiteralPath $Requested -PathType Leaf)) { throw ('signtool.exe not found at ' + $Requested) }
    return (Resolve-Path -LiteralPath $Requested).Path
  }
  $cmd = Get-Command 'signtool.exe' -ErrorAction SilentlyContinue
  if ($cmd -and $cmd.Source -and (Test-Path -LiteralPath $cmd.Source -PathType Leaf)) { return $cmd.Source }
  $kits = Join-Path $env:ProgramFiles 'Windows Kits\10\bin'
  if (-not (Test-Path -LiteralPath $kits -PathType Container)) {
    $kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\bin'
  }
  $candidates = @()
  if (Test-Path -LiteralPath $kits -PathType Container) {
    $candidates = @(Get-ChildItem -LiteralPath $kits -Directory -ErrorAction SilentlyContinue | ForEach-Object {
      $p = Join-Path $_.FullName 'x64\signtool.exe'
      if (Test-Path -LiteralPath $p -PathType Leaf) { Get-Item -LiteralPath $p }
    } | Sort-Object { $_.Directory.Parent.Name } -Descending)
  }
  if ($candidates.Count -eq 0) {
    throw 'signtool.exe was not found. Install the Windows SDK (Signing Tools) or pass -SignToolPath.'
  }
  return $candidates[0].FullName
}

function Get-SignToolVersion {
  param([string]$SignTool)
  try {
    $v = (Get-Item -LiteralPath $SignTool).VersionInfo
    return ([string]$v.FileVersion).Trim()
  } catch { return '' }
}

function Invoke-ProcessCapture {
  param([string]$FilePath, [string[]]$Arguments, [int]$TimeoutSeconds = 300)
  $psi = New-Object System.Diagnostics.ProcessStartInfo
  $psi.FileName = $FilePath
  $psi.Arguments = ($Arguments -join ' ')
  $psi.UseShellExecute = $false
  $psi.RedirectStandardOutput = $true
  $psi.RedirectStandardError = $true
  $psi.CreateNoWindow = $true
  $proc = New-Object System.Diagnostics.Process
  $proc.StartInfo = $psi
  $null = $proc.Start()
  $stdout = $proc.StandardOutput.ReadToEndAsync()
  $stderr = $proc.StandardError.ReadToEndAsync()
  if (-not $proc.WaitForExit($TimeoutSeconds * 1000)) {
    try { $proc.Kill() } catch { }
    return [pscustomobject]@{ ExitCode = -1; StdOut = ''; StdErr = 'timeout after ' + $TimeoutSeconds + 's' }
  }
  return [pscustomobject]@{ ExitCode = [int]$proc.ExitCode; StdOut = $stdout.Result; StdErr = $stderr.Result }
}

function Get-AuthSignatureInfo {
  param([string]$Path)
  $info = [ordered]@{
    status = 'Unknown'
    status_message = ''
    signer_subject = ''
    signer_thumbprint = ''
    signer_not_before = ''
    signer_not_after = ''
    timestamp_subject = ''
    timestamp_thumbprint = ''
    timestamp_time = ''
  }
  try {
    $sig = Get-AuthenticodeSignature -LiteralPath $Path
    $info.status = [string]$sig.Status
    $info.status_message = [string]$sig.StatusMessage
    if ($sig.SignerCertificate) {
      $info.signer_subject = [string]$sig.SignerCertificate.Subject
      $info.signer_thumbprint = [string]$sig.SignerCertificate.Thumbprint
      $info.signer_not_before = $sig.SignerCertificate.NotBefore.ToString('yyyy-MM-ddTHH:mm:ssK')
      $info.signer_not_after = $sig.SignerCertificate.NotAfter.ToString('yyyy-MM-ddTHH:mm:ssK')
    }
    if ($sig.TimeStamperCertificate) {
      $info.timestamp_subject = [string]$sig.TimeStamperCertificate.Subject
      $info.timestamp_thumbprint = [string]$sig.TimeStamperCertificate.Thumbprint
    }
    if ($sig.TimeStamperCertificate -or $sig.SignerCertificate) {
      try {
        if ($sig.TimeStamperCertificate) {
          # The timestamp token time is not exposed by Get-AuthenticodeSignature; signtool output is recorded separately.
          $info.timestamp_time = 'see signtool verify output'
        }
      } catch { }
    }
  } catch {
    $info.status_message = $_.Exception.Message
  }
  return $info
}

function Test-PeHasSignature {
  param([string]$Path)
  if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $null }
  if ([IO.Path]::GetExtension($Path).ToLowerInvariant() -notin @('.exe', '.dll')) { return 'not-applicable' }
  $fs = $null
  $br = $null
  try {
    $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
    if ($fs.Length -lt 0x100) { return $null }
    $br = New-Object IO.BinaryReader($fs)
    if ($br.ReadUInt16() -ne 0x5A4D) { return $null }
    $fs.Position = 0x3C
    $peOffset = $br.ReadInt32()
    if ($peOffset -le 0 -or ($peOffset + 0x100) -gt $fs.Length) { return $null }
    $fs.Position = $peOffset
    if ($br.ReadUInt32() -ne 0x00004550) { return $null }
    $fs.Position = $peOffset + 4 + 20
    $magic = $br.ReadUInt16()
    $dataDirOffset = -1
    if ($magic -eq 0x10B) { $dataDirOffset = $peOffset + 4 + 20 + 96 }
    elseif ($magic -eq 0x20B) { $dataDirOffset = $peOffset + 4 + 20 + 112 }
    else { return $null }
    $fs.Position = $dataDirOffset + (4 * 8)
    $rva = $br.ReadUInt32()
    $size = $br.ReadUInt32()
    return ($size -gt 0)
  } catch {
    return $null
  } finally {
    if ($br) { $br.Close() }
    if ($fs) { $fs.Close() }
  }
}

function Get-DefaultTargetFiles {
  param([string]$RepoRoot, [string]$SourceDir)
  $version = (Get-Content -LiteralPath (Join-Path $RepoRoot 'VERSION') -Raw -Encoding UTF8).Trim()
  $src = Resolve-InRepoPath -RepoRoot $RepoRoot -PathValue $SourceDir
  $list = New-Object System.Collections.Generic.List[string]
  foreach ($name in @(
      ('RenameHub-' + $version + '-setup.exe'),
      ('RenameHub-' + $version + '-portable.exe'),
      ('RenameHub-' + $version + '.msi')
    )) {
    $p = Join-Path $src $name
    if (Test-Path -LiteralPath $p -PathType Leaf) { $list.Add($p) } else { Write-WarnLine ('Default package not found: ' + $p) }
  }
  foreach ($rel in @(
      'build\bin\Release\RenameHubShellExt.dll',
      'build\bin\Release\rh-hub.exe',
      'build\bin\Release\rh-service.exe',
      'build\stage\win\RenameHub\RenameHub.exe'
    )) {
    $p = Join-Path $RepoRoot $rel
    if (Test-Path -LiteralPath $p -PathType Leaf) { $list.Add($p) }
  }
  return @($list.ToArray())
}

function Resolve-TargetFiles {
  param([string]$RepoRoot, [string]$SourceDir, [string[]]$Requested)
  if ($Requested -and $Requested.Count -gt 0) {
    $resolved = New-Object System.Collections.Generic.List[string]
    foreach ($f in $Requested) {
      $p = Resolve-InRepoPath -RepoRoot $RepoRoot -PathValue $f
      if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { throw ('Target file not found: ' + $p) }
      $resolved.Add($p)
    }
    return @($resolved.ToArray())
  }
  return @(Get-DefaultTargetFiles -RepoRoot $RepoRoot -SourceDir $SourceDir)
}

function Get-CertFromStore {
  param([string]$Thumbprint)
  $clean = ($Thumbprint -replace '\s', '').ToUpperInvariant()
  foreach ($store in @('Cert:\CurrentUser\My', 'Cert:\LocalMachine\My')) {
    $c = Get-ChildItem -Path $store -ErrorAction SilentlyContinue | Where-Object { $_.Thumbprint -eq $clean } | Select-Object -First 1
    if ($c) { return $c }
  }
  return $null
}

function New-TestCertificate {
  param([string]$EvidenceDir)
  $existing = @(Get-ChildItem -Path 'Cert:\CurrentUser\My' -ErrorAction SilentlyContinue | Where-Object { $_.Subject -like ($script:TestSubjectPrefix + '*') })
  if ($existing.Count -gt 0) {
    Write-WarnLine ('Existing test certificate(s) found in Cert:\CurrentUser\My: ' + (($existing | ForEach-Object { $_.Thumbprint }) -join ', '))
  }
  $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $script:TestSubject -FriendlyName $script:TestFriendlyName -CertStoreLocation 'Cert:\CurrentUser\My' -NotAfter (Get-Date).AddDays(30) -KeyUsage DigitalSignature -KeyAlgorithm RSA -KeyLength 2048 -HashAlgorithm SHA256
  $cerPath = Join-Path $EvidenceDir ('test-certificate-public-' + $cert.Thumbprint + '.cer')
  Export-Certificate -Cert $cert -FilePath $cerPath -Type CERT | Out-Null
  Write-Info ('  Test certificate created: ' + $cert.Subject)
  Write-Info ('  Thumbprint              : ' + $cert.Thumbprint)
  Write-Info ('  Valid                   : ' + $cert.NotBefore.ToString('yyyy-MM-ddTHH:mm:ssK') + ' -> ' + $cert.NotAfter.ToString('yyyy-MM-ddTHH:mm:ssK'))
  Write-Info ('  Public cert exported    : ' + $cerPath)
  Write-Info '  Private key stays in Cert:\CurrentUser\My and is never exported.'
  return [pscustomobject]@{ Cert = $cert; CerPath = $cerPath }
}

function Add-TestCertToRoot {
  param([System.Security.Cryptography.X509Certificates.X509Certificate2]$Cert, [string]$CerPath)
  $result = [ordered]@{ attempted = $true; added = $false; exit_code = $null; note = '' }
  if (-not (Test-Administrator)) {
    $result.attempted = $false
    $result.note = 'not elevated; test certificate was not added to LocalMachine\Root'
    return $result
  }
  $p = Start-Process -FilePath 'certutil.exe' -ArgumentList @('-addstore', '-f', 'Root', $CerPath) -PassThru -Wait -WindowStyle Hidden
  $result.exit_code = [int]$p.ExitCode
  $inRoot = @(Get-ChildItem -Path 'Cert:\LocalMachine\Root' -ErrorAction SilentlyContinue | Where-Object { $_.Thumbprint -eq $Cert.Thumbprint })
  $result.added = ($p.ExitCode -eq 0) -and ($inRoot.Count -gt 0)
  $result.note = if ($result.added) { 'temporarily added to LocalMachine\Root for verification only' } else { 'failed to add to LocalMachine\Root' }
  return $result
}

function Remove-TestCertFromRoot {
  param([string]$Thumbprint)
  $result = [ordered]@{ attempted = $true; removed = $false; exit_code = $null; still_present = $null }
  if (-not (Test-Administrator)) {
    $result.attempted = $false
    $result.removed = $true
    $result.still_present = $false
    return $result
  }
  $p = Start-Process -FilePath 'certutil.exe' -ArgumentList @('-delstore', 'Root', $Thumbprint) -PassThru -Wait -WindowStyle Hidden
  $result.exit_code = [int]$p.ExitCode
  $still = @(Get-ChildItem -Path 'Cert:\LocalMachine\Root' -ErrorAction SilentlyContinue | Where-Object { $_.Thumbprint -eq $Thumbprint })
  $result.still_present = ($still.Count -gt 0)
  $result.removed = -not $result.still_present
  return $result
}

function Remove-TestCertFromMy {
  param([string]$Thumbprint)
  $c = Get-ChildItem -Path 'Cert:\CurrentUser\My' -ErrorAction SilentlyContinue | Where-Object { $_.Thumbprint -eq $Thumbprint } | Select-Object -First 1
  if (-not $c) { return $false }
  if ($c.Subject -notlike ($script:TestSubjectPrefix + '*')) {
    throw ('Refusing to remove non-test certificate: ' + $c.Subject)
  }
  Remove-Item -LiteralPath ('Cert:\CurrentUser\My\' + $Thumbprint) -Force
  return $true
}

function Invoke-SignFile {
  param(
    [string]$SignTool,
    [string]$Path,
    [string]$Thumbprint,
    [string]$PfxPath,
    [string]$PfxPassword,
    [string]$TimestampUrl,
    [bool]$NoTimestamp,
    [bool]$AllowNoTimestampFallback
  )
  $result = [ordered]@{
    file = $Path
    command = ''
    exit_code = $null
    signed = $false
    timestamped = $false
    timestamp_url = ''
    timestamp_attempt_exit = $null
    timestamp_fallback_used = $false
    note = ''
  }
  $baseArgs = @('sign', '/fd', 'SHA256')
  if ($PfxPath) {
    $baseArgs += @('/f', $PfxPath)
    if ($PfxPassword) { $baseArgs += @('/p', $PfxPassword) }
  } else {
    $baseArgs += @('/sha1', $Thumbprint)
  }
  $attemptArgs = @()
  if (-not $NoTimestamp) {
    $attemptArgs = $baseArgs + @('/tr', $TimestampUrl, '/td', 'SHA256', $Path)
    $result.timestamp_url = $TimestampUrl
    $result.command = ($SignTool + ' ' + ($attemptArgs -join ' '))
    $run = Invoke-ProcessCapture -FilePath $SignTool -Arguments $attemptArgs
    $result.timestamp_attempt_exit = $run.ExitCode
    if ($run.ExitCode -eq 0) {
      $result.exit_code = $run.ExitCode
      $result.signed = $true
      $result.timestamped = $true
      return $result
    }
    $result.note = ('timestamped signing failed (exit ' + $run.ExitCode + '): ' + (($run.StdOut + ' ' + $run.StdErr) -replace '\s+', ' ').Trim())
    if (-not $AllowNoTimestampFallback) {
      $result.exit_code = $run.ExitCode
      return $result
    }
    $result.timestamp_fallback_used = $true
    Write-WarnLine ('Timestamped signing failed; retrying without a timestamp: ' + $Path)
  }
  $fallbackArgs = $baseArgs + @($Path)
  $result.command = ($SignTool + ' ' + ($fallbackArgs -join ' '))
  $run2 = Invoke-ProcessCapture -FilePath $SignTool -Arguments $fallbackArgs
  $result.exit_code = $run2.ExitCode
  $result.signed = ($run2.ExitCode -eq 0)
  $result.timestamped = $false
  if (-not $result.signed) {
    $result.note = (($result.note + ' ' + $run2.StdOut + ' ' + $run2.StdErr) -replace '\s+', ' ').Trim()
  }
  return $result
}

function Invoke-VerifyFile {
  param([string]$SignTool, [string]$Path)
  $run = Invoke-ProcessCapture -FilePath $SignTool -Arguments @('verify', '/pa', '/v', '/tw', $Path)
  $auth = Get-AuthSignatureInfo -Path $Path
  return [ordered]@{
    signtool_exit = $run.ExitCode
    signtool_output_tail = @((($run.StdOut + "`n" + $run.StdErr) -split "`r?`n") | Where-Object { $_.Trim() } | Select-Object -Last 8)
    authenticode_status = $auth.status
    authenticode_message = $auth.status_message
    signer_subject = $auth.signer_subject
    signer_thumbprint = $auth.signer_thumbprint
    timestamp_subject = $auth.timestamp_subject
    timestamp_thumbprint = $auth.timestamp_thumbprint
  }
}

function Write-EvidenceSummary {
  param([string]$EvidenceDir, [object]$Record, [string]$Title)
  $lines = New-Object System.Collections.Generic.List[string]
  $lines.Add('# ' + $Title)
  $lines.Add('')
  if ($Record.test_only) {
    $lines.Add('> **TEST CERTIFICATE - NOT A RELEASE SIGNATURE.** This run used a self-signed test certificate to validate the signing workflow only. The signed copies are NOT release artifacts and must not be distributed as a signed release.')
    $lines.Add('')
  }
  $lines.Add('| Item | Value |')
  $lines.Add('|---|---|')
  $lines.Add('| Action | ' + $Record.action + ' |')
  $lines.Add('| Generated at | ' + $Record.generated_at + ' |')
  $lines.Add('| Repo HEAD | ' + $Record.repo.head + ' |')
  $lines.Add('| Workspace dirty | ' + $Record.repo.dirty + ' |')
  $lines.Add('| Test only | ' + $Record.test_only + ' |')
  $lines.Add('| Release signature | ' + $Record.release_signature + ' |')
  $lines.Add('| Certificate subject | ' + $Record.certificate.subject + ' |')
  $lines.Add('| Certificate thumbprint | ' + $Record.certificate.thumbprint + ' |')
  $lines.Add('| Certificate kind | ' + $Record.certificate.kind + ' |')
  $lines.Add('| Certificate validity | ' + $Record.certificate.not_before + ' -> ' + $Record.certificate.not_after + ' |')
  $lines.Add('| Timestamp URL | ' + $Record.timestamp.url + ' |')
  $lines.Add('| signtool | ' + $Record.signtool.path + ' (' + $Record.signtool.version + ') |')
  $lines.Add('| Evidence dir | ' + $EvidenceDir + ' |')
  $lines.Add('')
  $lines.Add('## Files')
  $lines.Add('')
  $lines.Add('| File | Source | Signed | Timestamped | Sign exit | Verify exit | Authenticode | Chain trusted | SHA256 (signed) |')
  $lines.Add('|---|---|---|---|---|---|---|---|---|')
  foreach ($f in $Record.files) {
    $lines.Add('| ' + $f.name + ' | ' + $f.source + ' | ' + $f.sign.signed + ' | ' + $f.sign.timestamped + ' | ' + $f.sign.exit_code + ' | ' + $f.verify.signtool_exit + ' | ' + $f.verify.authenticode_status + ' | ' + $f.verify.chain_trusted + ' | ' + $f.sha256_signed + ' |')
  }
  $lines.Add('')
  $lines.Add('## Originals (artifacts/win and build binaries)')
  $lines.Add('')
  $lines.Add('| Original | SHA256 before | SHA256 after | Unchanged | PE signature before | PE signature after |')
  $lines.Add('|---|---|---|---|---|---|')
  foreach ($o in $Record.originals) {
    $lines.Add('| ' + $o.path + ' | ' + $o.sha256_before + ' | ' + $o.sha256_after + ' | ' + $o.unchanged + ' | ' + $o.pe_has_signature_before + ' | ' + $o.pe_has_signature_after + ' |')
  }
  $lines.Add('')
  $lines.Add('## Trust-store test (self-signed test certificate only)')
  $lines.Add('')
  $lines.Add('- Added to LocalMachine\Root: ' + $Record.trust_test.added)
  $lines.Add('- Verification with trust: ' + $Record.trust_test.verify_exit_with_trust + ' (signtool) / ' + $Record.trust_test.authenticode_with_trust)
  $lines.Add('- Removed from LocalMachine\Root: ' + $Record.trust_test.removed + ' (still present: ' + $Record.trust_test.still_present + ')')
  $lines.Add('- Verification after removal: ' + $Record.trust_test.authenticode_after_removal + ' (expected UnknownError for a self-signed test certificate)')
  $lines.Add('')
  if ($Record.notes.Count -gt 0) {
    $lines.Add('## Notes')
    $lines.Add('')
    foreach ($n in $Record.notes) { $lines.Add('- ' + $n) }
    $lines.Add('')
  }
  if ($Record.warnings.Count -gt 0) {
    $lines.Add('## Warnings')
    $lines.Add('')
    foreach ($w in $Record.warnings) { $lines.Add('- ' + $w) }
    $lines.Add('')
  }
  $lines.Add('_Generated locally by scripts/sign-windows-release.ps1. This is signing-readiness evidence, not an AcceptanceHub signature or a formal release signature._')
  $path = Join-Path $EvidenceDir 'summary.md'
  $utf8 = New-Object System.Text.UTF8Encoding($false)
  [IO.File]::WriteAllText($path, (($lines -join "`n") + "`n"), $utf8)
  return $path
}

function Write-EvidenceJson {
  param([string]$EvidenceDir, [object]$Record)
  $path = Join-Path $EvidenceDir 'signing-record.json'
  $json = $Record | ConvertTo-Json -Depth 16
  $utf8 = New-Object System.Text.UTF8Encoding($false)
  [IO.File]::WriteAllText($path, ($json + "`n"), $utf8)
  return $path
}

function Get-RepoHeadInfo {
  param([string]$RepoRoot)
  $head = ''
  $dirty = ''
  try {
    $git = Get-Command 'git.exe' -ErrorAction SilentlyContinue
    if ($git) {
      $head = [string](& $git.Source -C $RepoRoot rev-parse --short HEAD 2>$null)
      $st = @(& $git.Source -C $RepoRoot status --porcelain=v1 2>$null | Where-Object { $_ -and $_.Trim().Length -gt 0 })
      $dirty = [string]$st.Count
    }
  } catch { }
  return [ordered]@{ head = $head.Trim(); dirty = $dirty.Trim() }
}

# ---------------------------------------------------------------------------
# Action: ListTestCerts
# ---------------------------------------------------------------------------
$repoRoot = Get-RepoRoot

if ($Action -eq 'ListTestCerts') {
  $certs = @(Get-ChildItem -Path 'Cert:\CurrentUser\My' -ErrorAction SilentlyContinue | Where-Object { $_.Subject -like ($script:TestSubjectPrefix + '*') })
  Write-Section 'Test certificates in Cert:\CurrentUser\My'
  if ($certs.Count -eq 0) { Write-Info '  (none)' }
  foreach ($c in $certs) {
    Write-Info ('  ' + $c.Thumbprint + '  ' + $c.Subject + '  ' + $c.NotBefore.ToString('yyyy-MM-dd') + ' -> ' + $c.NotAfter.ToString('yyyy-MM-dd'))
  }
  exit 0
}

# ---------------------------------------------------------------------------
# Action: CleanupTestCert
# ---------------------------------------------------------------------------
if ($Action -eq 'CleanupTestCert') {
  $targets = @()
  if ($CertificateThumbprint) {
    $c = Get-ChildItem -Path 'Cert:\CurrentUser\My' -ErrorAction SilentlyContinue | Where-Object { $_.Thumbprint -eq ($CertificateThumbprint -replace '\s', '').ToUpperInvariant() } | Select-Object -First 1
    if ($c -and $c.Subject -like ($script:TestSubjectPrefix + '*')) { $targets = @($c) }
  } elseif ($AllTestCerts) {
    $targets = @(Get-ChildItem -Path 'Cert:\CurrentUser\My' -ErrorAction SilentlyContinue | Where-Object { $_.Subject -like ($script:TestSubjectPrefix + '*') })
  } else {
    throw 'CleanupTestCert requires -CertificateThumbprint <thumb> or -AllTestCerts. Only test certificates (subject contains "RenameHub TEST ONLY") are removed.'
  }
  Write-Section ('Removing ' + $targets.Count + ' test certificate(s)')
  foreach ($c in $targets) {
    if ($c.Subject -notlike ($script:TestSubjectPrefix + '*')) { Write-WarnLine ('Skipping non-test certificate: ' + $c.Subject); continue }
    $rootRes = Remove-TestCertFromRoot -Thumbprint $c.Thumbprint
    $myRemoved = Remove-TestCertFromMy -Thumbprint $c.Thumbprint
    Write-Info ('  ' + $c.Thumbprint + '  removed_from_my=' + $myRemoved + '  removed_from_root=' + $rootRes.removed + '  root_still_present=' + $rootRes.still_present)
  }
  exit 0
}

# ---------------------------------------------------------------------------
# Action: NewTestCert
# ---------------------------------------------------------------------------
$signTool = Find-SignTool -Requested $SignToolPath

if ($Action -eq 'NewTestCert') {
  $evidence = Resolve-EvidenceDir -RepoRoot $repoRoot -Requested $EvidenceDir
  Write-Section 'Create self-signed TEST code-signing certificate'
  $created = New-TestCertificate -EvidenceDir $evidence
  $head = Get-RepoHeadInfo -RepoRoot $repoRoot
  $record = [ordered]@{
    schema = 'renamehub-signing-record/1.0'
    action = 'NewTestCert'
    generated_at = (Get-Date).ToString('yyyy-MM-ddTHH:mm:ssK')
    repo = $head
    test_only = $true
    release_signature = $false
    certificate = [ordered]@{
      subject = $created.Cert.Subject
      thumbprint = $created.Cert.Thumbprint
      serial = $created.Cert.SerialNumber
      not_before = $created.Cert.NotBefore.ToString('yyyy-MM-ddTHH:mm:ssK')
      not_after = $created.Cert.NotAfter.ToString('yyyy-MM-ddTHH:mm:ssK')
      kind = 'self-signed-test'
      public_cert_file = $created.CerPath
      private_key_exported = $false
    }
    timestamp = [ordered]@{ url = ''; requested = $false }
    signtool = [ordered]@{ path = $signTool; version = (Get-SignToolVersion -SignTool $signTool) }
    files = @()
    originals = @()
    trust_test = [ordered]@{ added = $false; removed = $false; still_present = $null; verify_exit_with_trust = $null; authenticode_with_trust = ''; authenticode_after_removal = '' }
    warnings = @('TEST CERTIFICATE - NOT A RELEASE SIGNATURE. Self-signed test certificate created only to validate the signing workflow.')
    notes = @('Private key stays in Cert:\CurrentUser\My and is never exported. Run -Action CleanupTestCert -AllTestCerts after the workflow test.')
  }
  $null = Write-EvidenceJson -EvidenceDir $evidence -Record $record
  $null = Write-EvidenceSummary -EvidenceDir $evidence -Record $record -Title 'RenameHub code-signing readiness: test certificate'
  Write-Info ('  Evidence: ' + $evidence)
  Write-Info '  TEST CERTIFICATE - NOT A RELEASE SIGNATURE.'
  exit 0
}

# ---------------------------------------------------------------------------
# Action: Verify
# ---------------------------------------------------------------------------
if ($Action -eq 'Verify') {
  $targets = Resolve-TargetFiles -RepoRoot $repoRoot -SourceDir $SourceDir -Requested $Files
  Write-Section ('Verify ' + $targets.Count + ' file(s)')
  $failed = 0
  foreach ($t in $targets) {
    $v = Invoke-VerifyFile -SignTool $signTool -Path $t
    $ok = ($v.signtool_exit -eq 0) -and ($v.authenticode_status -eq 'Valid')
    if (-not $ok) { $failed++ }
    Write-Info ('  ' + [IO.Path]::GetFileName($t) + '  signtool=' + $v.signtool_exit + '  authenticode=' + $v.authenticode_status + '  signer=' + $v.signer_thumbprint)
  }
  if ($failed -gt 0) {
    Write-WarnLine ($failed + ' file(s) did not verify with a trusted chain. A self-signed test certificate is expected to report UnknownError until it is trusted.')
    exit 1
  }
  Write-Info 'All files verified.'
  exit 0
}

# ---------------------------------------------------------------------------
# Action: Sign / TestFlow
# ---------------------------------------------------------------------------
$isTestFlow = ($Action -eq 'TestFlow')
$evidence = Resolve-EvidenceDir -RepoRoot $repoRoot -Requested $EvidenceDir
$stamp = Get-Timestamp
$signedRootDefault = if ($isTestFlow) { Join-Path $repoRoot ('build\signing\' + $stamp + '\signed') } else { Join-Path $repoRoot ('build\signing\' + $stamp + '\signed') }
$outDir = if ($OutputDir) { Resolve-InRepoPath -RepoRoot $repoRoot -PathValue $OutputDir } else { $signedRootDefault }
$outDir = Assert-InRepo -RepoRoot $repoRoot -FullPath $outDir -Label 'OutputDir'

$winDir = [IO.Path]::GetFullPath((Join-Path $repoRoot 'artifacts\win')).TrimEnd('\')
$outFull = [IO.Path]::GetFullPath($outDir).TrimEnd('\')
$touchingWin = ($outFull -eq $winDir) -or ($outFull.StartsWith($winDir + '\', [System.StringComparison]::OrdinalIgnoreCase))
if ($touchingWin -and -not ($InPlace -and $AllowFormalArtifactOverwrite)) {
  throw ('Refusing to write signed files into artifacts/win (' + $outDir + '). Use a copy directory (default) or pass BOTH -InPlace and -AllowFormalArtifactOverwrite as the release manager.')
}
if ($InPlace -and -not $AllowFormalArtifactOverwrite) {
  throw '-InPlace requires -AllowFormalArtifactOverwrite (explicit release-manager opt-in).'
}

$targets = Resolve-TargetFiles -RepoRoot $repoRoot -SourceDir $SourceDir -Requested $Files
if ($targets.Count -eq 0) { throw 'No files selected for signing.' }

Write-Section ('RenameHub signing: action=' + $Action + ', test=' + ($TestCertificate -or $isTestFlow) + ', files=' + $targets.Count)
Write-Info ('  Repo   : ' + $repoRoot)
Write-Info ('  Output : ' + $outDir + $(if ($InPlace) { ' (IN PLACE)' } else { ' (signed copies)' }))
Write-Info ('  Evidence: ' + $evidence)
Write-Info ('  signtool: ' + $signTool + ' (' + (Get-SignToolVersion -SignTool $signTool) + ')')

$createdTest = $null
$cert = $null
$testOnly = $false
$releaseSignature = $false
$warnings = New-Object System.Collections.Generic.List[string]
$notes = New-Object System.Collections.Generic.List[string]

if ($isTestFlow) {
  Write-Section 'Step 1/5: create self-signed TEST certificate'
  $createdTest = New-TestCertificate -EvidenceDir $evidence
  $cert = $createdTest.Cert
  $testOnly = $true
} else {
  if ($PfxPath) {
    $pfxFull = Resolve-InRepoPath -RepoRoot $repoRoot -PathValue $PfxPath
    if (-not (Test-Path -LiteralPath $pfxFull -PathType Leaf)) { throw ('PFX not found: ' + $pfxFull) }
    $cert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($pfxFull, $PfxPassword, [System.Security.Cryptography.X509Certificates.X509KeyStorageFlags]::EphemeralKeySet)
    $PfxPath = $pfxFull
  } elseif ($CertificateThumbprint) {
    $cert = Get-CertFromStore -Thumbprint $CertificateThumbprint
    if (-not $cert) { throw ('Code-signing certificate not found in Cert:\CurrentUser\My or Cert:\LocalMachine\My: ' + $CertificateThumbprint) }
    if (-not $cert.HasPrivateKey) { throw ('Certificate has no accessible private key: ' + $cert.Thumbprint) }
  } else {
    throw 'Sign requires -CertificateThumbprint <thumb> or -PfxPath <file> (or use -Action TestFlow with a self-signed test certificate).'
  }
  $isTestCert = ($cert.Subject -like ($script:TestSubjectPrefix + '*')) -or $TestCertificate
  if ($isTestCert) { $testOnly = $true; $warnings.Add('TEST CERTIFICATE - NOT A RELEASE SIGNATURE.') }
  if (-not $testOnly -and $ConfirmReleaseSigning) { $releaseSignature = $true }
  if (-not $testOnly -and -not $ConfirmReleaseSigning) {
    $warnings.Add('A non-test certificate was used but -ConfirmReleaseSigning was not passed; release_signature=false in this record.')
  }
}
if ($testOnly) {
  $warnings.Add('TEST CERTIFICATE - NOT A RELEASE SIGNATURE. Signed copies are workflow-validation output only and must not be distributed as a signed release.')
}

Write-Section 'Step 2/5: snapshot originals (hashes and PE signature state)'
$originals = New-Object System.Collections.Generic.List[object]
$originalMap = @{}
foreach ($t in $targets) {
  $h = Get-Sha256Lower -Path $t
  $pe = Test-PeHasSignature -Path $t
  $entry = [ordered]@{
    path = (Get-RelativePathSafe -RepoRoot $repoRoot -FullPath $t)
    full_path = $t
    sha256_before = $h
    pe_has_signature_before = $pe
  }
  $originals.Add($entry)
  $originalMap[$t] = $entry
  Write-Info ('  ' + [IO.Path]::GetFileName($t) + '  sha256=' + $h + '  pe_signature=' + $pe)
}

if (-not $InPlace) {
  if (-not (Test-Path -LiteralPath $outDir -PathType Container)) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }
}

$fileRecords = New-Object System.Collections.Generic.List[object]
$signFailures = 0

Write-Section 'Step 3/5: sign (copies unless -InPlace) and verify'
$i = 0
foreach ($t in $targets) {
  $i++
  $name = [IO.Path]::GetFileName($t)
  if ($InPlace) {
    $work = $t
  } else {
    $work = Join-Path $outDir $name
    if (Test-Path -LiteralPath $work -PathType Leaf) { Remove-Item -LiteralPath $work -Force }
    Copy-Item -LiteralPath $t -Destination $work -Force
  }
  $beforeHash = Get-Sha256Lower -Path $work
  Write-Info ('  [' + $i + '/' + $targets.Count + '] signing ' + $name)
  $signRes = Invoke-SignFile -SignTool $signTool -Path $work -Thumbprint $cert.Thumbprint -PfxPath $PfxPath -PfxPassword $PfxPassword -TimestampUrl $TimestampUrl -NoTimestamp ([bool]$NoTimestamp) -AllowNoTimestampFallback ([bool]($AllowNoTimestampFallback -or $isTestFlow))
  $afterHash = Get-Sha256Lower -Path $work
  $verifyRes = Invoke-VerifyFile -SignTool $signTool -Path $work
  $chainTrusted = ($verifyRes.signtool_exit -eq 0) -and ($verifyRes.authenticode_status -eq 'Valid')
  if (-not $signRes.signed) { $signFailures++ }
  $rec = [ordered]@{
    name = $name
    source = (Get-RelativePathSafe -RepoRoot $repoRoot -FullPath $t)
    signed_copy = (Get-RelativePathSafe -RepoRoot $repoRoot -FullPath $work)
    in_place = [bool]$InPlace
    size = (Get-Item -LiteralPath $work).Length
    sha256_before_sign = $beforeHash
    sha256_signed = $afterHash
    sign = $signRes
    verify = [ordered]@{
      signtool_exit = $verifyRes.signtool_exit
      signtool_output_tail = $verifyRes.signtool_output_tail
      authenticode_status = $verifyRes.authenticode_status
      authenticode_message = $verifyRes.authenticode_message
      signer_subject = $verifyRes.signer_subject
      signer_thumbprint = $verifyRes.signer_thumbprint
      timestamp_subject = $verifyRes.timestamp_subject
      timestamp_thumbprint = $verifyRes.timestamp_thumbprint
      chain_trusted = $chainTrusted
    }
  }
  $fileRecords.Add($rec)
  Write-Info ('      signed=' + $signRes.signed + ' timestamped=' + $signRes.timestamped + ' verify=' + $verifyRes.signtool_exit + '/' + $verifyRes.authenticode_status + ' chain_trusted=' + $chainTrusted)
}

Write-Section 'Step 4/5: trust-store verification (test certificate only) and original-integrity check'
$trustTest = [ordered]@{
  added = $false
  removed = $false
  still_present = $null
  verify_exit_with_trust = $null
  authenticode_with_trust = ''
  authenticode_after_removal = ''
  note = ''
}
if ($testOnly -and $isTestFlow -and -not $NoTrustStore) {
  $addRes = Add-TestCertToRoot -Cert $cert -CerPath $createdTest.CerPath
  $trustTest.added = $addRes.added
  $trustTest.note = $addRes.note
  if ($addRes.added) {
    $first = $fileRecords[0]
    $firstPath = Join-Path $repoRoot ($first.signed_copy.Replace('/', '\'))
    $vTrust = Invoke-VerifyFile -SignTool $signTool -Path $firstPath
    $trustTest.verify_exit_with_trust = $vTrust.signtool_exit
    $trustTest.authenticode_with_trust = $vTrust.authenticode_status
    $first.verify.signtool_exit = $vTrust.signtool_exit
    $first.verify.authenticode_status = $vTrust.authenticode_status
    $first.verify.authenticode_message = $vTrust.authenticode_message
    $first.verify.signtool_output_tail = $vTrust.signtool_output_tail
    $first.verify.chain_trusted = (($vTrust.signtool_exit -eq 0) -and ($vTrust.authenticode_status -eq 'Valid'))
    Write-Info ('  With temporary trust: signtool=' + $vTrust.signtool_exit + ' authenticode=' + $vTrust.authenticode_status)
    # Re-verify every file now that the chain is trusted.
    foreach ($fr in $fileRecords) {
      $p = Join-Path $repoRoot ($fr.signed_copy.Replace('/', '\'))
      $vt = Invoke-VerifyFile -SignTool $signTool -Path $p
      $fr.verify.signtool_exit = $vt.signtool_exit
      $fr.verify.authenticode_status = $vt.authenticode_status
      $fr.verify.authenticode_message = $vt.authenticode_message
      $fr.verify.chain_trusted = (($vt.signtool_exit -eq 0) -and ($vt.authenticode_status -eq 'Valid'))
    }
    $remRes = Remove-TestCertFromRoot -Thumbprint $cert.Thumbprint
    $trustTest.removed = $remRes.removed
    $trustTest.still_present = $remRes.still_present
    $authAfter = Get-AuthSignatureInfo -Path $firstPath
    $trustTest.authenticode_after_removal = $authAfter.status
    Write-Info ('  Trust certificate removed: ' + $remRes.removed + ' (still present=' + $remRes.still_present + '); authenticode after removal=' + $authAfter.status)
  } else {
    Write-WarnLine ('Could not add the test certificate to LocalMachine\Root: ' + $addRes.note)
  }
} else {
  $trustTest.note = if ($NoTrustStore) { 'skipped by -NoTrustStore' } else { 'not applicable (no self-signed test certificate trust test)' }
}

foreach ($t in $targets) {
  $entry = $originalMap[$t]
  $hAfter = Get-Sha256Lower -Path $t
  $peAfter = Test-PeHasSignature -Path $t
  $entry['sha256_after'] = $hAfter
  $entry['unchanged'] = ($hAfter -eq $entry['sha256_before'])
  $entry['pe_has_signature_after'] = $peAfter
  if (-not $entry['unchanged']) {
    $warnings.Add('Original file changed during signing: ' + $entry['path'])
  }
}

Write-Section 'Step 5/5: write evidence and clean up'
$head = Get-RepoHeadInfo -RepoRoot $repoRoot
$record = [ordered]@{
  schema = 'renamehub-signing-record/1.0'
  action = $Action
  generated_at = (Get-Date).ToString('yyyy-MM-ddTHH:mm:ssK')
  repo = $head
  test_only = [bool]$testOnly
  release_signature = [bool]$releaseSignature
  certificate = [ordered]@{
    subject = $cert.Subject
    thumbprint = $cert.Thumbprint
    serial = $cert.SerialNumber
    not_before = $cert.NotBefore.ToString('yyyy-MM-ddTHH:mm:ssK')
    not_after = $cert.NotAfter.ToString('yyyy-MM-ddTHH:mm:ssK')
    kind = $(if ($testOnly) { 'self-signed-test' } else { 'provided-certificate' })
    public_cert_file = $(if ($createdTest) { $createdTest.CerPath } else { '' })
    private_key_exported = $false
  }
  timestamp = [ordered]@{
    requested = (-not $NoTimestamp)
    url = $(if ($NoTimestamp) { '' } else { $TimestampUrl })
    fallback_without_timestamp_used = [bool](@($fileRecords | Where-Object { $_.sign.timestamp_fallback_used }).Count -gt 0)
  }
  signtool = [ordered]@{ path = $signTool; version = (Get-SignToolVersion -SignTool $signTool) }
  output_dir = $outDir
  in_place = [bool]$InPlace
  files = @($fileRecords.ToArray())
  originals = @($originals.ToArray())
  trust_test = $trustTest
  warnings = @($warnings | Select-Object -Unique)
  notes = @(
    'This is signing-readiness evidence produced locally; it is not an AcceptanceHub verification or a formal release signature.',
    'artifacts/win originals are untouched unless -InPlace -AllowFormalArtifactOverwrite was passed; SHA256SUMS.txt and release-manifest.json must be regenerated after any formal in-place signing.',
    'Signed copies are kept under build/ (git-ignored) for inspection; they are not release deliverables.',
    'A self-signed test certificate is expected to report Authenticode UnknownError (untrusted chain) unless it is temporarily trusted for verification; the trust test above records both states and removes the certificate from LocalMachine\Root afterwards.'
  )
}

if ($signFailures -gt 0) {
  $warnings.Add(([string]$signFailures + ' file(s) failed to sign.'))
}
$jsonPath = Write-EvidenceJson -EvidenceDir $evidence -Record $record
$summaryPath = Write-EvidenceSummary -EvidenceDir $evidence -Record $record -Title $(if ($testOnly) { 'RenameHub code-signing readiness: TEST CERTIFICATE workflow (NOT A RELEASE SIGNATURE)' } else { 'RenameHub code-signing readiness: signing record' })

# SHA256SUMS for the evidence folder (not for signed copies)
$sumsLines = New-Object System.Collections.Generic.List[string]
foreach ($f in @(Get-ChildItem -LiteralPath $evidence -File | Sort-Object Name)) {
  if ($f.Name -eq 'SHA256SUMS.txt') { continue }
  $sumsLines.Add(((Get-Sha256Lower -Path $f.FullName) + '  ' + $f.Name))
}
$utf8 = New-Object System.Text.UTF8Encoding($false)
[IO.File]::WriteAllText((Join-Path $evidence 'SHA256SUMS.txt'), (($sumsLines -join "`n") + "`n"), $utf8)

if ($isTestFlow -and -not $KeepTestCert) {
  $removedMy = Remove-TestCertFromMy -Thumbprint $cert.Thumbprint
  Write-Info ('  Test certificate removed from Cert:\CurrentUser\My: ' + $removedMy)
} elseif ($isTestFlow -and $KeepTestCert) {
  $notes.Add('Test certificate kept in Cert:\CurrentUser\My by -KeepTestCert; remove it with -Action CleanupTestCert -AllTestCerts.')
  $null = Write-EvidenceJson -EvidenceDir $evidence -Record $record
  $null = Write-EvidenceSummary -EvidenceDir $evidence -Record $record -Title 'RenameHub code-signing readiness: TEST CERTIFICATE workflow (NOT A RELEASE SIGNATURE)'
}
if ($CleanupSignedCopies -and -not $InPlace) {
  Remove-Item -LiteralPath $outDir -Recurse -Force -ErrorAction SilentlyContinue
  Write-Info ('  Signed copies removed: ' + $outDir)
}

Write-Section 'Result'
$overall = if ($signFailures -eq 0) { 'PASS' } else { 'FAIL' }
Write-Info ('  Overall : ' + $overall + ' (signed=' + @($fileRecords | Where-Object { $_.sign.signed }).Count + '/' + $fileRecords.Count + ', signed_failures=' + $signFailures + ')')
Write-Info ('  Test only / release signature : ' + $testOnly + ' / ' + $releaseSignature)
Write-Info ('  Signed copies : ' + $outDir)
Write-Info ('  Evidence      : ' + $evidence)
Write-Info ('  Summary       : ' + $summaryPath)
Write-Info ('  Record        : ' + $jsonPath)
if ($testOnly) { Write-WarnLine 'TEST CERTIFICATE - NOT A RELEASE SIGNATURE. Do not ship the signed copies as a release.' }
if ($signFailures -gt 0) { exit 1 }
exit 0
