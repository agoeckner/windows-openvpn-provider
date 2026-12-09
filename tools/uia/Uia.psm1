# UI Automation helpers for driving the WinUI app in tests.
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes, System.Drawing, System.Windows.Forms
$script:Root = [System.Windows.Automation.AutomationElement]::RootElement
$script:TreeScope = [System.Windows.Automation.TreeScope]
$script:AE = [System.Windows.Automation.AutomationElement]

function Start-OvpnApp {
    $pfn = (Get-AppxPackage OvpnPlugin.Dev).PackageFamilyName
    Get-Process VpnPluginForOpenVpn -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Process "shell:AppsFolder\$pfn!App"
    for ($i = 0; $i -lt 60; $i++) {
        $w = Get-OvpnWindow
        if ($w) { Start-Sleep -Milliseconds 800; return $w }
        Start-Sleep -Milliseconds 500
    }
    throw 'app window did not appear'
}

function Get-OvpnWindow {
    $cond = New-Object System.Windows.Automation.PropertyCondition($AE::NameProperty, 'VPN Plugin for OpenVPN')
    $Root.FindFirst($TreeScope::Children, $cond)
}

function Find-ById($parent, [string]$id) {
    $cond = New-Object System.Windows.Automation.PropertyCondition($AE::AutomationIdProperty, $id)
    $parent.FindFirst($TreeScope::Descendants, $cond)
}

function Find-ByName($parent, [string]$name) {
    $cond = New-Object System.Windows.Automation.PropertyCondition($AE::NameProperty, $name)
    $parent.FindFirst($TreeScope::Descendants, $cond)
}

function Invoke-Element($el) {
    $el.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
}

function Select-Profile($win, [string]$name) {
    $item = Find-ByName $win $name
    if (-not $item) { throw "profile '$name' not in list" }
    # The ListViewItem is the selectable ancestor of the named StackPanel.
    $walker = [System.Windows.Automation.TreeWalker]::ControlViewWalker
    $el = $item
    while ($el -and -not $el.GetCurrentPropertyValue($AE::IsSelectionItemPatternAvailableProperty)) { $el = $walker.GetParent($el) }
    $el.GetCurrentPattern([System.Windows.Automation.SelectionItemPattern]::Pattern).Select()
    Start-Sleep -Milliseconds 600
}

function Get-Text($win, [string]$id) {
    $el = Find-ById $win $id
    if (-not $el) { return $null }
    try { return $el.GetCurrentPattern([System.Windows.Automation.ValuePattern]::Pattern).Current.Value } catch { }
    try { return $el.GetCurrentPattern([System.Windows.Automation.TextPattern]::Pattern).DocumentRange.GetText(-1) } catch { }
    return $el.Current.Name
}

function Set-Text($win, [string]$id, [string]$text) {
    (Find-ById $win $id).GetCurrentPattern([System.Windows.Automation.ValuePattern]::Pattern).SetValue($text)
    Start-Sleep -Milliseconds 300
}

function Get-InfoBar($win) {
    $info = Find-ById $win 'Info'
    if (-not $info) { return '' }
    $texts = $info.FindAll($TreeScope::Descendants, [System.Windows.Automation.Condition]::TrueCondition) |
        Where-Object { $_.Current.ControlType -eq [System.Windows.Automation.ControlType]::Text } | ForEach-Object { $_.Current.Name }
    ($texts -join ' | ')
}

function Save-WindowShot($win, [string]$path) {
    $r = $win.Current.BoundingRectangle
    $bmp = New-Object System.Drawing.Bitmap([int]$r.Width, [int]$r.Height)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen([int]$r.X, [int]$r.Y, 0, 0, $bmp.Size)
    $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose()
}

if (-not ('OvpnW32' -as [type])) {
    Add-Type @"
using System; using System.Runtime.InteropServices; using System.Text;
public static class OvpnW32 {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumChildWindows(IntPtr p, EnumProc cb, IntPtr l);
  [DllImport("user32.dll")] public static extern int GetDlgCtrlID(IntPtr h);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassName(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr SendMessage(IntPtr h, uint m, IntPtr w, string l);
  [DllImport("user32.dll")] public static extern IntPtr SendMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindow(string c, string t);
}
"@
}

# The new file picker doesn't expose the filename box to UI Automation; drive it with Win32
# messages instead: WM_SETTEXT on the Edit with control id 1148, then WM_COMMAND IDOK.
function Complete-OpenDialog([string]$path, [int]$timeoutSeconds = 10) {
    $deadline = (Get-Date).AddSeconds($timeoutSeconds)
    do { $dlg = [OvpnW32]::FindWindow('#32770', 'Open'); if ($dlg -ne [IntPtr]::Zero) { break }; Start-Sleep -Milliseconds 300 } while ((Get-Date) -lt $deadline)
    if ($dlg -eq [IntPtr]::Zero) { throw 'Open dialog not found' }
    Start-Sleep -Milliseconds 500
    $script:edit1148 = [IntPtr]::Zero
    $cb = [OvpnW32+EnumProc]{ param($h, $l)
        $sb = New-Object System.Text.StringBuilder 64; [void][OvpnW32]::GetClassName($h, $sb, 64)
        if ($sb.ToString() -eq 'Edit' -and [OvpnW32]::GetDlgCtrlID($h) -eq 1148) { $script:edit1148 = $h }
        return $true }
    [void][OvpnW32]::EnumChildWindows($dlg, $cb, [IntPtr]::Zero)
    if ($script:edit1148 -eq [IntPtr]::Zero) { throw 'filename box not found' }
    [void][OvpnW32]::SendMessage($script:edit1148, 0x000C, [IntPtr]::Zero, $path)   # WM_SETTEXT
    [void][OvpnW32]::SendMessage($dlg, 0x0111, [IntPtr]1, [IntPtr]::Zero)          # WM_COMMAND IDOK
}

Export-ModuleMember -Function *
