<#
.SYNOPSIS
  Builds the plug-in, registers the package loose (needs Developer Mode) and optionally
  (re)creates a VPN profile from an .ovpn file.
.EXAMPLE
  tools\Register-Dev.ps1 -OvpnFile C:\path\client.ovpn -ProfileName OvpnTest
.PARAMETER ForceTunnel
  Create the profile with SplitTunneling off (all traffic through the VPN). Default: split.
#>
param(
    [string]$OvpnFile,
    [string]$ProfileName = 'OvpnTest',
    [string]$ServerAddress, # default: host of the first "remote" line
    [switch]$ForceTunnel,
    [switch]$NoBuild,
    [switch]$ProfileOnly
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root 'out\build\x64'
$stage = Join-Path $root 'out\pkg'
$pkgName = 'OvpnPlugin.Dev'

if (-not $ProfileOnly) {
    if (-not $NoBuild) {
        & cmd /c "`"$root\tools\vsdev.cmd`" cmake --build --preset x64" | Out-Host
        if ($LASTEXITCODE) { throw 'build failed' }
    }
    $existing = Get-AppxPackage -Name $pkgName
    if ($existing) {
        Get-VpnConnection | Where-Object { $_.ConnectionStatus -eq 'Connected' } | ForEach-Object { rasdial $_.Name /disconnect | Out-Null }
        Get-Process ovpn-plugin-host -ErrorAction SilentlyContinue | Stop-Process -Force
        Remove-AppxPackage $existing.PackageFullName
    }
    if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
    New-Item -ItemType Directory -Force "$stage\Assets" | Out-Null
    Copy-Item "$root\package\AppxManifest.xml" $stage
    Copy-Item "$root\package\Assets\*" "$stage\Assets"
    Copy-Item "$build\ovpn-plugin-host.exe", "$build\ovpn_plugin.dll" $stage
    Add-AppxPackage -Register "$stage\AppxManifest.xml"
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
    $cfg = '<OpenVPN><![CDATA[' + $ovpn.Replace(']]>', ']]]]><![CDATA[>') + ']]></OpenVPN>'
    if (Get-VpnConnection -Name $ProfileName -ErrorAction SilentlyContinue) {
        rasdial $ProfileName /disconnect | Out-Null
        Remove-VpnConnection -Name $ProfileName -Force
    }
    Add-VpnConnection -Name $ProfileName -ServerAddress $ServerAddress -PlugInApplicationID $pkg.PackageFamilyName `
        -CustomConfiguration $cfg -SplitTunneling:(-not $ForceTunnel) -RememberCredential:$false -Force
    Write-Host "Profile '$ProfileName' -> $ServerAddress ($(if ($ForceTunnel) { 'force tunnel' } else { 'split tunnel' }))"
    Write-Host "Log: $env:LOCALAPPDATA\Packages\$($pkg.PackageFamilyName)\LocalState\plugin.log"
}
