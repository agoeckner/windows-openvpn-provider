<#
.SYNOPSIS
  Builds the app and plug-in into a signed MSIX: out\msix\<Platform>\*.msix.
.DESCRIPTION
  Packaging runs unsigned (the packaging task can't use a password-protected PFX, APPX0105);
  this script then signs with signtool from the pinned Microsoft.Windows.SDK.BuildTools package.

  Certificate: -CertPath/-CertPassword, or the OVPN_CERT_PFX (path) and OVPN_CERT_PASSWORD
  environment variables (CI). A PFX without a password works too: omit both password options.
  Create a test certificate with tools\New-DevCertificate.ps1.
.EXAMPLE
  tools\Build-Msix.ps1 -CertPath out\cert\OvpnPluginDev.pfx -CertPassword (Read-Host -AsSecureString)
.EXAMPLE
  tools\Build-Msix.ps1 -Platform ARM64 -NoSign
#>
param(
    [ValidateSet('x64', 'ARM64')][string]$Platform = 'x64',
    [ValidateSet('Debug', 'Release')][string]$Configuration = 'Release',
    [string]$CertPath = $env:OVPN_CERT_PFX,
    [securestring]$CertPassword,
    [string]$TimestampUrl, # e.g. http://timestamp.digicert.com for real certificates
    [switch]$NoSign
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$outDir = Join-Path $root "out\msix\$Platform"
$proj = Join-Path $root 'app\VpnPluginForOpenVpn.csproj'

if (-not $NoSign) {
    if (-not $CertPath) { throw 'No certificate: pass -CertPath (or set OVPN_CERT_PFX), or -NoSign.' }
    $CertPath = (Resolve-Path $CertPath).Path
    if (-not $CertPassword) {
        # No password given (or a blank OVPN_CERT_PASSWORD): the PFX has none.
        $CertPassword = if ($env:OVPN_CERT_PASSWORD) { ConvertTo-SecureString $env:OVPN_CERT_PASSWORD -AsPlainText -Force }
                        else { [securestring]::new() }
    }
    # Check the certificate before a long build: subject must match the manifest Publisher.
    $pfx = [Security.Cryptography.X509Certificates.X509Certificate2]::new($CertPath, $CertPassword)
    $publisher = ([xml](Get-Content (Join-Path $root 'app\Package.appxmanifest'))).Package.Identity.Publisher
    if ($pfx.Subject -ne $publisher) { throw "Certificate subject '$($pfx.Subject)' must equal the manifest Publisher '$publisher'." }
    if ($pfx.NotAfter -lt (Get-Date)) { throw "Certificate expired on $($pfx.NotAfter)." }
}

if (Test-Path $outDir) { Remove-Item -Recurse -Force $outDir }
& dotnet build $proj -c $Configuration "-p:Platform=$Platform" `
    -p:GenerateAppxPackageOnBuild=true "-p:AppxPackageDir=$outDir/" | Out-Host
if ($LASTEXITCODE) { throw 'build failed' }

$msix = Get-ChildItem $outDir -Recurse -Filter *.msix | Select-Object -First 1
if (-not $msix) { throw "no .msix produced under $outDir" }

if (-not $NoSign) {
    # signtool from the same SDK BuildTools package the project restores (pinned version).
    $ver = ([xml](Get-Content $proj)).Project.ItemGroup.PackageReference |
        Where-Object Include -eq 'Microsoft.Windows.SDK.BuildTools' | Select-Object -Expand Version
    $nuget = if ($env:NUGET_PACKAGES) { $env:NUGET_PACKAGES } else { Join-Path $env:USERPROFILE '.nuget\packages' }
    $signtool = Get-ChildItem (Join-Path $nuget "microsoft.windows.sdk.buildtools\$ver\bin") -Recurse -Filter signtool.exe |
        Where-Object { $_.Directory.Name -eq 'x64' } | Select-Object -First 1
    if (-not $signtool) { throw "signtool.exe not found in Microsoft.Windows.SDK.BuildTools $ver" }

    $plain = [Net.NetworkCredential]::new('', $CertPassword).Password
    $signArgs = @('sign', '/fd', 'SHA256', '/f', $CertPath)
    if ($plain) { $signArgs += @('/p', $plain) } # a PFX without a password needs no /p
    if ($TimestampUrl) { $signArgs += @('/tr', $TimestampUrl, '/td', 'SHA256') }
    & $signtool.FullName @signArgs $msix.FullName | Out-Host
    if ($LASTEXITCODE) { throw 'signing failed' }
    $sig = Get-AuthenticodeSignature $msix.FullName
    Write-Host "Signed by $($sig.SignerCertificate.Subject) ($($sig.SignerCertificate.Thumbprint))"
}
Write-Host "Package: $($msix.FullName) ($([math]::Round($msix.Length / 1MB, 1)) MB)"
