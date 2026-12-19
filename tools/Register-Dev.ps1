<#
.SYNOPSIS
  Builds the app (which builds the native plug-in), registers the package loose (needs
  Developer Mode) and optionally (re)creates a VPN profile from an .ovpn file.
.EXAMPLE
  tools\Register-Dev.ps1 -OvpnFile C:\path\client.ovpn -ProfileName OvpnTest
.PARAMETER ForceTunnel
  Create the profile with SplitTunneling off (all traffic through the VPN). Default: split.
.PARAMETER ServerRouting
  "Use server default": routing follows the server's redirect-gateway (stored as split tunnel
  plus <Routing>server</Routing>). Overrides -ForceTunnel.
#>
param(
    [string]$OvpnFile,
    [string]$ProfileName = 'OvpnTest',
    [string]$ServerAddress, # default: host of the first "remote" line
    [switch]$ForceTunnel,
    [switch]$ServerRouting,
    [ValidateSet('Debug', 'Release')][string]$Configuration = 'Debug',
    [switch]$NoBuild,
    [switch]$ProfileOnly
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$layout = Join-Path $root "app\bin\x64\$Configuration\net10.0-windows10.0.26100.0\win-x64"
$pkgName = 'OvpnPlugin.Dev'

if (-not $ProfileOnly) {
    # Stop this package's processes first: the build overwrites files they hold open.
    # Only this plug-in's own profiles are disconnected; other VPNs are left alone.
    $existing = Get-AppxPackage -Name $pkgName
    if ($existing) {
        Get-VpnConnection | Where-Object {
            $_.ConnectionStatus -eq 'Connected' -and $_.PlugInApplicationID -eq $existing.PackageFamilyName
        } | ForEach-Object { rasdial $_.Name /disconnect | Out-Null }
        Get-Process ovpn-plugin-host, VpnPluginForOpenVpn -ErrorAction SilentlyContinue | Stop-Process -Force
        Start-Sleep -Milliseconds 500
    }
    if (-not $NoBuild) {
        & dotnet build "$root\app\VpnPluginForOpenVpn.csproj" -c $Configuration -p:Platform=x64 | Out-Host
        if ($LASTEXITCODE) { throw 'build failed' }
    }
    if ($existing) { Remove-AppxPackage $existing.PackageFullName }
    Add-AppxPackage -Register "$layout\AppxManifest.xml"
    $pkg = Get-AppxPackage -Name $pkgName
    Write-Host "Registered $($pkg.PackageFullName)"
    # Lets the app container reach servers on this machine's own addresses (UDP tests).
    CheckNetIsolation LoopbackExempt -a "-n=$($pkg.PackageFamilyName)" | Out-Null
}

if ($OvpnFile) {
    $pkg = Get-AppxPackage -Name $pkgName
    $ovpn = [IO.File]::ReadAllText((Resolve-Path $OvpnFile))
    if (-not $ServerAddress) {
        $m = [regex]::Match($ovpn, '(?m)^\s*remote\s+(\S+)')
        if (-not $m.Success) { throw 'no "remote" line in the profile; pass -ServerAddress' }
        $ServerAddress = $m.Groups[1].Value
    }
    # Same envelope as src/common/config_xml.cpp: CDATA, with "]]>" split across sections.
    $routing = if ($ServerRouting) { '<Routing>server</Routing>' } else { '' }
    $cfg = '<OpenVPN>' + $routing + '<![CDATA[' + $ovpn.Replace(']]>', ']]]]><![CDATA[>') + ']]></OpenVPN>'
    if ($ServerRouting) { $ForceTunnel = $false }
    if (Get-VpnConnection -Name $ProfileName -ErrorAction SilentlyContinue) {
        rasdial $ProfileName /disconnect | Out-Null
        Remove-VpnConnection -Name $ProfileName -Force
    }
    Add-VpnConnection -Name $ProfileName -ServerAddress $ServerAddress -PlugInApplicationID $pkg.PackageFamilyName `
        -CustomConfiguration $cfg -SplitTunneling:(-not $ForceTunnel) -RememberCredential:$false -Force
    Write-Host "Profile '$ProfileName' -> $ServerAddress ($(if ($ServerRouting) { 'server default' } elseif ($ForceTunnel) { 'force tunnel' } else { 'split tunnel' }))"
    Write-Host "Log: $env:LOCALAPPDATA\Packages\$($pkg.PackageFamilyName)\LocalState\plugin.log"
}
