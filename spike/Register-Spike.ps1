<#
.SYNOPSIS
  Builds the Phase 0 spike, registers it loose (Developer Mode) and (re)creates a test VPN profile.
.PARAMETER Server
  Bare host or IP of the toy server.
.PARAMETER Options
  key=value lines for the spike plug-in (see parse_options in plugin/plugin.cpp).
#>
param(
    [string]$Server = '192.168.1.236',
    [string]$ProfileName = 'OvpnSpike',
    [string[]]$Options = @('proto=udp', 'port=40001'),
    [switch]$NoBuild,
    [switch]$ProfileOnly
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root 'out\spike'
$stage = Join-Path $root 'out\spike-pkg'

if (-not $ProfileOnly) {
    if (-not $NoBuild) {
        & cmd /c "`"$root\tools\vsdev.cmd`" cmake --build `"$build`"" | Out-Host
        if ($LASTEXITCODE) { throw 'build failed' }
    }
    $existing = Get-AppxPackage -Name OvpnSpike
    if ($existing) {
        # Disconnect first so the host process releases the DLL.
        rasdial $ProfileName /disconnect | Out-Null
        Remove-AppxPackage $existing.PackageFullName
    }
    if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
    New-Item -ItemType Directory -Force "$stage\Assets" | Out-Null
    Copy-Item "$PSScriptRoot\package\AppxManifest.xml" $stage
    Copy-Item "$PSScriptRoot\package\Assets\*" "$stage\Assets"
    Copy-Item "$build\ovpn-spike-host.exe", "$build\ovpn_spike_plugin.dll" $stage
    Add-AppxPackage -Register "$stage\AppxManifest.xml"
    $pkg = Get-AppxPackage -Name OvpnSpike
    Write-Host "Registered $($pkg.PackageFullName)"
    # An app container cannot reach the machine's own addresses without this.
    CheckNetIsolation LoopbackExempt -a "-n=$($pkg.PackageFamilyName)" | Out-Null
}

$pkg = Get-AppxPackage -Name OvpnSpike
$Options = @($Options | ForEach-Object { $_ -split "," })
$cfg = "<Spike><![CDATA[`n" + ($Options -join "`n") + "`n]]></Spike>"
if (Get-VpnConnection -Name $ProfileName -ErrorAction SilentlyContinue) {
    rasdial $ProfileName /disconnect | Out-Null
    Remove-VpnConnection -Name $ProfileName -Force
}
Add-VpnConnection -Name $ProfileName -ServerAddress $Server -PlugInApplicationID $pkg.PackageFamilyName `
    -CustomConfiguration $cfg -SplitTunneling -RememberCredential:$false -Force
Write-Host "Profile $ProfileName -> $Server : $($Options -join ', ')"
Write-Host "Log: $env:LOCALAPPDATA\Packages\$($pkg.PackageFamilyName)\LocalState\spike.log"
