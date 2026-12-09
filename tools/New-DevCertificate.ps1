<#
.SYNOPSIS
  Creates a self-signed code-signing certificate for test MSIX builds.
.DESCRIPTION
  The subject must equal the Publisher in app\Package.appxmanifest (CN=OvpnPluginDev).
  Writes <OutDir>\OvpnPluginDev.pfx (private key, password-protected) and .cer (public part).
  out\ is git-ignored; never commit the PFX.

  To install a package signed with it, the .cer must be trusted on that machine:
    Import-Certificate -FilePath out\cert\OvpnPluginDev.cer -CertStoreLocation Cert:\LocalMachine\TrustedPeople
  (elevated), or pass -Trust here from an elevated prompt.
.EXAMPLE
  tools\New-DevCertificate.ps1 -Password (Read-Host -AsSecureString 'PFX password')
#>
param(
    [Parameter(Mandatory)][securestring]$Password,
    [string]$Subject = 'CN=OvpnPluginDev',
    [string]$OutDir,
    [int]$Years = 2,
    [switch]$Trust
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if (-not $OutDir) { $OutDir = Join-Path $root 'out\cert' }
New-Item -ItemType Directory -Force $OutDir | Out-Null

$manifest = [xml](Get-Content (Join-Path $root 'app\Package.appxmanifest'))
$publisher = $manifest.Package.Identity.Publisher
if ($publisher -ne $Subject) {
    Write-Warning "Subject '$Subject' differs from the manifest Publisher '$publisher': packages signed with it won't install."
}

$cert = New-SelfSignedCertificate -Type Custom -Subject $Subject -FriendlyName 'VPN Plugin for OpenVPN (test signing)' `
    -KeyUsage DigitalSignature -KeyAlgorithm RSA -KeyLength 3072 -HashAlgorithm SHA256 `
    -CertStoreLocation Cert:\CurrentUser\My -NotAfter (Get-Date).AddYears($Years) `
    -TextExtension @('2.5.29.37={text}1.3.6.1.5.5.7.3.3', '2.5.29.19={text}')
try {
    $base = Join-Path $OutDir ($Subject -replace '^CN=', '')
    Export-PfxCertificate -Cert $cert -FilePath "$base.pfx" -Password $Password | Out-Null
    Export-Certificate -Cert $cert -FilePath "$base.cer" | Out-Null
} finally {
    # The PFX is the only copy we keep; don't leave the private key in the user store.
    Remove-Item "Cert:\CurrentUser\My\$($cert.Thumbprint)"
}
Write-Host "Wrote $base.pfx and $base.cer (thumbprint $($cert.Thumbprint), expires $($cert.NotAfter.ToString('yyyy-MM-dd')))"

if ($Trust) {
    Import-Certificate -FilePath "$base.cer" -CertStoreLocation Cert:\LocalMachine\TrustedPeople | Out-Null
    Write-Host 'Trusted in LocalMachine\TrustedPeople.'
}
