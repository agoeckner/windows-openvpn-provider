<#
.SYNOPSIS
  UI Automation tests for the management app. Needs: the package registered (Register-Dev.ps1),
  the test server, and profiles OvpnUdp, OvpnTcp (split) and OvpnEmpty (<OpenVPN/>).
.PARAMETER OvpnFile
  An .ovpn file to import through the file picker.
#>
param([Parameter(Mandatory)][string]$OvpnFile)
$ErrorActionPreference = 'Stop'
# The file picker rejects forward slashes and relative paths.
$OvpnFile = (Resolve-Path $OvpnFile).ProviderPath
Import-Module (Join-Path $PSScriptRoot 'Uia.psm1') -Force
$script:fails = 0
function Check([string]$what, [bool]$ok, [string]$detail = '') {
    if ($ok) { Write-Host "PASS  $what" } else { $script:fails++; Write-Host "FAIL  $what  $detail" -ForegroundColor Red }
}
function Wait-Until([scriptblock]$cond, [int]$seconds = 20) {
    $deadline = (Get-Date).AddSeconds($seconds)
    while ((Get-Date) -lt $deadline) { if (& $cond) { return $true }; Start-Sleep -Milliseconds 500 }
    return $false
}
function Click($w, $id) { Invoke-Element (Find-ById $w $id); Start-Sleep -Milliseconds 500 }

# Fixture: OvpnEmpty as created in Settings (no configuration).
$pfn = (Get-AppxPackage OvpnPlugin.Dev).PackageFamilyName
if (Get-VpnConnection -Name OvpnEmpty -ErrorAction SilentlyContinue) { Remove-VpnConnection -Name OvpnEmpty -Force }
Add-VpnConnection -Name OvpnEmpty -ServerAddress 172.19.82.153 -PlugInApplicationID $pfn -CustomConfiguration '<OpenVPN/>' -SplitTunneling -Force

$w = Start-OvpnApp

# 1. connect / disconnect from the app
Select-Profile $w 'OvpnUdp'
Click $w 'ConnectButton'
Check 'connect via app' (Wait-Until { (Get-Text $w 'ConnectionText') -eq 'Connected' }) (Get-Text $w 'ConnectionText')
Check 'traffic through tunnel' (Test-Connection 10.66.0.1 -Count 2 -Quiet)
Click $w 'ConnectButton'
Check 'disconnect via app' (Wait-Until { (Get-Text $w 'ConnectionText') -eq 'Disconnected' })

# 2. edit split tunneling and save
Select-Profile $w 'OvpnTcp'
Check 'clean profile: Save disabled' (-not (Find-ById $w 'SaveButton').Current.IsEnabled)
$toggle = Find-ById $w 'SplitToggle'
$toggle.GetCurrentPattern([System.Windows.Automation.TogglePattern]::Pattern).Toggle(); Start-Sleep -Milliseconds 400
Check 'edit: Save enabled' ((Find-ById $w 'SaveButton').Current.IsEnabled)
Click $w 'SaveButton'
Check 'save split=off' (Wait-Until { -not (Get-VpnConnection -Name OvpnTcp).SplitTunneling } 10)
Check 'after save: Save disabled' (-not (Find-ById $w 'SaveButton').Current.IsEnabled)
$toggle.GetCurrentPattern([System.Windows.Automation.TogglePattern]::Pattern).Toggle(); Start-Sleep -Milliseconds 400
Click $w 'SaveButton'
Check 'save split=on' (Wait-Until { (Get-VpnConnection -Name OvpnTcp).SplitTunneling } 10)

# 3. rename: blocked while connected; disconnect allowed with unsaved edits; rename works
Click $w 'ConnectButton'
Check 'connect TCP' (Wait-Until { (Get-Text $w 'ConnectionText') -eq 'Connected' } 30)
Set-Text $w 'NameBox' 'OvpnTcpRenamed'
Click $w 'SaveButton'
Check 'rename blocked while connected' ((Get-InfoBar $w) -match 'Disconnect before renaming') (Get-InfoBar $w)
Click $w 'ConnectButton'
Check 'disconnect with unsaved edits' (Wait-Until { (Get-Text $w 'ConnectionText') -eq 'Disconnected' })
Click $w 'SaveButton'
Check 'renamed in Windows' (Wait-Until { (Get-VpnConnection -Name OvpnTcpRenamed -ErrorAction SilentlyContinue) -and -not (Get-VpnConnection -Name OvpnTcp -ErrorAction SilentlyContinue) } 10)
Start-Sleep 3
Select-Profile $w 'OvpnTcpRenamed'
Set-Text $w 'NameBox' 'OvpnTcp'
Click $w 'SaveButton'
Check 'renamed back' (Wait-Until { Get-VpnConnection -Name OvpnTcp -ErrorAction SilentlyContinue } 10)
Start-Sleep 3

# 4. invalid configuration
Select-Profile $w 'OvpnUdp'
$orig = Get-Text $w 'ConfigBox'
Set-Text $w 'ConfigBox' "this is not an openvpn profile"
Check 'invalid config summary' ((Get-Text $w 'SummaryText') -match 'Configuration problem') (Get-Text $w 'SummaryText')
Click $w 'SaveButton'
Check 'invalid config not saved' ((Get-InfoBar $w) -match 'problem') (Get-InfoBar $w)
Set-Text $w 'ConfigBox' $orig
Check 'restored: Save disabled' (-not (Find-ById $w 'SaveButton').Current.IsEnabled)

# 5. profile created without configuration (as in Settings)
Select-Profile $w 'OvpnEmpty'
Check 'empty profile warning' ((Get-InfoBar $w) -match 'no OpenVPN configuration') (Get-InfoBar $w)
Set-Text $w 'ConfigBox' ([IO.File]::ReadAllText($OvpnFile))
Click $w 'SaveButton'
Check 'empty profile now configured' (Wait-Until { (Get-VpnConnection -Name OvpnEmpty).CustomConfiguration.OuterXml -match 'CDATA|client' } 10)
Click $w 'ConnectButton'
Check 'connect formerly empty profile' (Wait-Until { (Get-Text $w 'ConnectionText') -eq 'Connected' } 30)
Click $w 'ConnectButton'
[void](Wait-Until { (Get-Text $w 'ConnectionText') -eq 'Disconnected' })

# 6. add through the file picker, then delete with confirmation
Click $w 'AddButton'
$picked = $true
try { Complete-OpenDialog $OvpnFile } catch { $picked = $false; Write-Host $_ }
Check 'file picker completed' $picked
$newName = [IO.Path]::GetFileNameWithoutExtension($OvpnFile)
Check 'imported item shown' (Wait-Until { (Get-Text $w 'NameBox') -eq $newName } 10) (Get-Text $w 'NameBox')
Check 'imported config valid' ((Get-Text $w 'SummaryText') -match '^Server ') (Get-Text $w 'SummaryText')
Click $w 'SaveButton'
Check 'imported profile saved' (Wait-Until { Get-VpnConnection -Name $newName -ErrorAction SilentlyContinue } 10)
Start-Sleep 3
Select-Profile $w $newName
Click $w 'DeleteButton'
$confirm = $null
[void](Wait-Until { $script:confirm = Find-ByName $w 'Delete'; $c = $w.FindAll([System.Windows.Automation.TreeScope]::Descendants, (New-Object System.Windows.Automation.PropertyCondition([System.Windows.Automation.AutomationElement]::NameProperty, 'Delete'))); $c.Count -ge 2 } 10)
$buttons = $w.FindAll([System.Windows.Automation.TreeScope]::Descendants, (New-Object System.Windows.Automation.PropertyCondition([System.Windows.Automation.AutomationElement]::NameProperty, 'Delete')))
$primary = $buttons | Where-Object { $_.Current.AutomationId -ne 'DeleteButton' } | Select-Object -First 1
Check 'delete confirmation shown' ($primary -ne $null)
if ($primary) { Invoke-Element $primary }
Check 'profile deleted' (Wait-Until { -not (Get-VpnConnection -Name $newName -ErrorAction SilentlyContinue) } 10)

$errors = Join-Path $env:LOCALAPPDATA "Packages\$((Get-AppxPackage OvpnPlugin.Dev).PackageFamilyName)\LocalState\app-errors.log"
Check 'no app errors logged' (-not (Test-Path $errors)) $(if (Test-Path $errors) { Get-Content $errors -Tail 3 })
Write-Host "`n$fails failure(s)"
exit $fails
