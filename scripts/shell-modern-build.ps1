<#
.SYNOPSIS
  Builds and signs the RenameHub Windows 11 modern context menu sparse MSIX.

.DESCRIPTION
  The sparse package contains only AppxManifest.xml and the package logo assets.
  RenameHubShellExt.dll and RenameHub.exe stay in the normal installation
  directory, which is supplied later to Add-AppxPackage -ExternalLocation by
  scripts/shell-modern-register.ps1.

  Signing:
    * -CertPfx <path> signs with a real/test PFX (production or prepared cert).
    * Without -CertPfx the script creates (or reuses) a self-signed development
      certificate in Cert:\CurrentUser\My and signs the package with it. The
      certificate is NOT trusted and the package is NOT installed here; the
      register script performs trust + registration. Never ship a test-signed
      package as a production release.

  The output directory defaults to build\shell-modern\package (build artifacts,
  not source) and contains:
    RenameHubContextMenu-<version>-x64-sparse.msix
    build-info.json
    signing\  (PFX/CER for the test certificate, if one was created)

  ASCII-only so Windows PowerShell 5.1 reads it consistently on any code page.

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-build.ps1

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\shell-modern-build.ps1 -CertPfx .\release.pfx -CertPassword '***' -TimestampUrl http://timestamp.digicert.com
#>
[CmdletBinding()]
param(
  [string]$OutputDir = '',
  [string]$Version = '',
  [string]$IdentityName = 'RenameHubContextMenu',
  [string]$Publisher = 'CN=RenameHub',
  [string]$CertPfx = '',
  [string]$CertPassword = '',
  [string]$TestCertPassword = 'RenameHubTest!2026',
  [string]$TimestampUrl = '',
  [string]$MakeAppxPath = '',
  [string]$SignToolPath = '',
  [switch]$SkipSign,
  [switch]$KeepStaging
)

$ErrorActionPreference = 'Stop'

function Write-Step([string]$Message) {
  Write-Host ('[shell-modern-build] ' + $Message)
}

function Find-SdkTool {
  param([string]$Name, [string]$Explicit)
  if ($Explicit) {
    if (-not (Test-Path -LiteralPath $Explicit -PathType Leaf)) {
      throw ('Specified tool not found: ' + $Explicit)
    }
    return (Resolve-Path -LiteralPath $Explicit).Path
  }
  $command = Get-Command $Name -ErrorAction SilentlyContinue
  if ($command) {
    return $command.Source
  }
  $roots = @()
  if (${env:ProgramFiles(x86)}) { $roots += (Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\bin') }
  if ($env:ProgramFiles) { $roots += (Join-Path $env:ProgramFiles 'Windows Kits\10\bin') }
  foreach ($root in $roots) {
    if (-not (Test-Path -LiteralPath $root)) { continue }
    $candidates = Get-ChildItem -LiteralPath $root -Directory -ErrorAction SilentlyContinue |
      Sort-Object Name -Descending |
      ForEach-Object { Join-Path $_.FullName ('x64\' + $Name) }
    foreach ($candidate in $candidates) {
      if (Test-Path -LiteralPath $candidate -PathType Leaf) {
        return $candidate
      }
    }
  }
  throw ('Could not find ' + $Name + '. Install the Windows 10/11 SDK or pass the explicit path.')
}

function Convert-ToFourPartVersion {
  param([string]$Value)
  $trimmed = $Value.Trim()
  if ($trimmed -notmatch '^\d+(\.\d+){0,3}$') {
    throw ('Version must have 1-4 numeric parts: ' + $Value)
  }
  $parts = @($trimmed.Split('.'))
  while ($parts.Count -lt 4) { $parts += '0' }
  foreach ($part in $parts) {
    $number = 0
    if (-not [int]::TryParse($part, [ref]$number) -or $number -lt 0 -or $number -gt 65535) {
      throw ('Invalid version part: ' + $part)
    }
  }
  return ($parts -join '.')
}

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
if (-not $OutputDir) {
  $OutputDir = Join-Path $repoRoot 'build\shell-modern\package'
}
if (-not (Test-Path -LiteralPath $OutputDir)) {
  New-Item -ItemType Directory -Force -Path $OutputDir | Out-Null
}
$OutputDir = (Resolve-Path -LiteralPath $OutputDir).Path

$manifestSource = Join-Path $repoRoot 'packaging\windows\msix\AppxManifest.xml'
$assetsSource = Join-Path $repoRoot 'packaging\windows\msix\Assets'
if (-not (Test-Path -LiteralPath $manifestSource -PathType Leaf)) {
  throw ('Manifest not found: ' + $manifestSource)
}
if (-not (Test-Path -LiteralPath $assetsSource -PathType Container)) {
  throw ('Assets directory not found: ' + $assetsSource)
}

if (-not $Version) {
  $versionFile = Join-Path $repoRoot 'VERSION'
  if (-not (Test-Path -LiteralPath $versionFile -PathType Leaf)) {
    throw ('VERSION file not found: ' + $versionFile)
  }
  $Version = (Get-Content -LiteralPath $versionFile -Raw).Trim()
}
$packageVersion = Convert-ToFourPartVersion -Value $Version

$stage = Join-Path $OutputDir 'stage'
if (Test-Path -LiteralPath $stage) {
  Remove-Item -LiteralPath $stage -Recurse -Force
}
New-Item -ItemType Directory -Force -Path (Join-Path $stage 'Assets') | Out-Null

# Stage the manifest and rewrite Identity attributes (keeps the committed
# manifest as the single source of truth for the extension declarations).
$doc = New-Object System.Xml.XmlDocument
$doc.PreserveWhitespace = $true
$doc.Load($manifestSource)
$identity = $doc.DocumentElement.SelectSingleNode("*[local-name()='Identity']")
if ($null -eq $identity) {
  throw 'AppxManifest.xml has no Identity element'
}
$identity.SetAttribute('Name', $IdentityName)
$identity.SetAttribute('Publisher', $Publisher)
$identity.SetAttribute('Version', $packageVersion)
$stagedManifest = Join-Path $stage 'AppxManifest.xml'
$settings = New-Object System.Xml.XmlWriterSettings
$settings.Encoding = New-Object System.Text.UTF8Encoding($false)
$settings.Indent = $true
$settings.OmitXmlDeclaration = $false
$writer = [System.Xml.XmlWriter]::Create($stagedManifest, $settings)
try {
  $doc.Save($writer)
} finally {
  $writer.Close()
}
Copy-Item -Path (Join-Path $assetsSource '*') -Destination (Join-Path $stage 'Assets') -Force

$makeappx = Find-SdkTool -Name 'makeappx.exe' -Explicit $MakeAppxPath
$msixName = 'RenameHubContextMenu-' + $packageVersion + '-x64-sparse.msix'
$msixPath = Join-Path $OutputDir $msixName
if (Test-Path -LiteralPath $msixPath) {
  Remove-Item -LiteralPath $msixPath -Force
}

Write-Step ('packing ' + $msixName)
$packOutput = & $makeappx pack /o /d $stage /nv /p $msixPath 2>&1
$packExit = $LASTEXITCODE
$packOutput | ForEach-Object { Write-Host ('  ' + $_) }
if ($packExit -ne 0 -or -not (Test-Path -LiteralPath $msixPath -PathType Leaf)) {
  throw ('makeappx failed with exit code ' + $packExit)
}

$signed = $false
$testCert = $false
$certThumbprint = ''
$certSubject = ''
$certCerPath = ''
$certPfxPath = ''
$signingDir = Join-Path $OutputDir 'signing'

if ($SkipSign) {
  Write-Step 'signing skipped (-SkipSign); the package cannot be installed until signed'
} else {
  $signTool = Find-SdkTool -Name 'signtool.exe' -Explicit $SignToolPath
  if (-not (Test-Path -LiteralPath $signingDir)) {
    New-Item -ItemType Directory -Force -Path $signingDir | Out-Null
  }
  if ($CertPfx) {
    if (-not (Test-Path -LiteralPath $CertPfx -PathType Leaf)) {
      throw ('Certificate PFX not found: ' + $CertPfx)
    }
    $certPfxPath = (Resolve-Path -LiteralPath $CertPfx).Path
    $signArgs = @('sign', '/fd', 'SHA256', '/f', $certPfxPath)
    if ($CertPassword) { $signArgs += @('/p', $CertPassword) }
    if ($TimestampUrl) { $signArgs += @('/tr', $TimestampUrl, '/td', 'SHA256') }
    $signArgs += $msixPath
    Write-Step ('signing with PFX ' + $certPfxPath)
    $signOutput = & $signTool @signArgs 2>&1
    $signExit = $LASTEXITCODE
    $signOutput | ForEach-Object { Write-Host ('  ' + $_) }
    if ($signExit -ne 0) {
      throw ('signtool failed with exit code ' + $signExit)
    }
    $signed = $true
    $signer = (Get-AuthenticodeSignature -LiteralPath $msixPath).SignerCertificate
    if ($signer) {
      $certThumbprint = $signer.Thumbprint
      $certSubject = $signer.Subject
    }
  } else {
    # Development/test signing certificate. Never use for a production release.
    $testCert = $true
    $friendlyName = 'RenameHub Shell Context Menu TEST ONLY - NOT FOR RELEASE'
    $cert = Get-ChildItem 'Cert:\CurrentUser\My' -ErrorAction SilentlyContinue |
      Where-Object {
        $_.Subject -eq $Publisher -and
        $_.FriendlyName -eq $friendlyName -and
        $_.NotAfter -gt (Get-Date).AddDays(30) -and
        $_.HasPrivateKey
      } |
      Sort-Object NotAfter -Descending |
      Select-Object -First 1
    if ($null -eq $cert) {
      Write-Step ('creating test signing certificate for ' + $Publisher)
      $cert = New-SelfSignedCertificate -Type Custom -Subject $Publisher `
        -KeyUsage DigitalSignature -FriendlyName $friendlyName `
        -CertStoreLocation 'Cert:\CurrentUser\My' `
        -TextExtension @('2.5.29.37={text}1.3.6.1.5.5.7.3.3', '2.5.29.19={text}') `
        -NotAfter (Get-Date).AddYears(2)
    } else {
      Write-Step ('reusing test signing certificate ' + $cert.Thumbprint)
    }
    $certThumbprint = $cert.Thumbprint
    $certSubject = $cert.Subject
    $certPfxPath = Join-Path $signingDir 'RenameHubTestSigning.pfx'
    $certCerPath = Join-Path $signingDir 'RenameHubTestSigning.cer'
    $securePassword = ConvertTo-SecureString -String $TestCertPassword -Force -AsPlainText
    Export-PfxCertificate -Cert $cert -FilePath $certPfxPath -Password $securePassword | Out-Null
    Export-Certificate -Cert $cert -FilePath $certCerPath | Out-Null
    Write-Step ('signing with test certificate ' + $certThumbprint)
    $signOutput = & $signTool sign /fd SHA256 /f $certPfxPath /p $TestCertPassword $msixPath 2>&1
    $signExit = $LASTEXITCODE
    $signOutput | ForEach-Object { Write-Host ('  ' + $_) }
    if ($signExit -ne 0) {
      throw ('signtool failed with exit code ' + $signExit)
    }
    $signed = $true
  }
}

$sha256 = (Get-FileHash -LiteralPath $msixPath -Algorithm SHA256).Hash
$info = [ordered]@{
  IdentityName = $IdentityName
  Version = $packageVersion
  Publisher = $Publisher
  MsixPath = $msixPath
  Sha256 = $sha256
  Signed = $signed
  TestCertificate = $testCert
  CertThumbprint = $certThumbprint
  CertSubject = $certSubject
  CertCerPath = $certCerPath
  CertPfxPath = $certPfxPath
  BuiltAt = (Get-Date).ToString('o')
  ExternalLocationRequired = $true
  MinWindowsBuild = 22621
  ManifestSource = $manifestSource
}
$infoPath = Join-Path $OutputDir 'build-info.json'
$info | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $infoPath -Encoding UTF8

if (-not $KeepStaging -and (Test-Path -LiteralPath $stage)) {
  Remove-Item -LiteralPath $stage -Recurse -Force
}

Write-Step ('msix: ' + $msixPath)
Write-Step ('sha256: ' + $sha256)
Write-Step ('build info: ' + $infoPath)
if ($testCert) {
  Write-Step 'WARNING: package is signed with a self-signed TEST certificate only.'
}
Write-Host ('SHELL_MODERN_BUILD_OK msix=' + $msixPath + ' version=' + $packageVersion + ' sha256=' + $sha256)
