# Opt-in only, on the unlocked test desktop used by verify-package. UIA locates
# the control, but the Windows input path must deliver the click after dismissal.
param(
    [Parameter(Mandatory)][int]$CoreId,
    [Parameter(Mandatory)][IntPtr]$SettingsWindow,
    [ValidateRange(1, 10000)][int]$Cycles = 2,
    [string]$RecoveryDirectory = ''
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName UIAutomationClient
if (!('AtriumVerify.Desktop' -as [type])) {
    Add-Type -Namespace AtriumVerify -Name Desktop -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern IntPtr SetThreadDpiAwarenessContext(IntPtr context);
[System.Runtime.InteropServices.DllImport("user32.dll", CharSet=System.Runtime.InteropServices.CharSet.Unicode)]
public static extern IntPtr FindWindow(string cls, string name);
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern bool IsWindowVisible(IntPtr hwnd);
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern IntPtr GetForegroundWindow();
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern bool GetWindowRect(IntPtr hwnd, out Rect rect);
public struct Rect { public int Left, Top, Right, Bottom; }
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern IntPtr GetAncestor(IntPtr hwnd, uint flags);
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern IntPtr WindowFromPoint(long xy);
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern bool SetCursorPos(int x, int y);
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern void mouse_event(uint flags, int x, int y, uint data, UIntPtr extra);
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern void keybd_event(byte key, byte scan, uint flags, UIntPtr extra);
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern int GetWindowRgn(IntPtr hwnd, IntPtr region);
[System.Runtime.InteropServices.DllImport("gdi32.dll")]
public static extern IntPtr CreateRectRgn(int left, int top, int right, int bottom);
[System.Runtime.InteropServices.DllImport("gdi32.dll")]
public static extern bool DeleteObject(IntPtr obj);
'@
}
function Wait-DesktopState([string]$Expectation, [scriptblock]$Ready) {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    while (!(& $Ready)) {
        if ($timer.Elapsed.TotalSeconds -ge 10) {
            $active = [AtriumVerify.Desktop]::GetForegroundWindow()
            $pad = [AtriumVerify.Desktop]::FindWindow('AtriumSurface', 'Atrium Launchpad')
            throw "Desktop cycle $i timed out waiting for $Expectation (foreground=$active, launchpad=$pad, settings=$SettingsWindow)"
        }
        Start-Sleep -Milliseconds 30
    }
}
function Send-DesktopShortcut([byte[]]$Keys) {
    foreach ($key in $Keys) { [AtriumVerify.Desktop]::keybd_event($key, 0, 0, [UIntPtr]::Zero) }
    for ($k = $Keys.Length - 1; $k -ge 0; $k--) {
        [AtriumVerify.Desktop]::keybd_event($Keys[$k], 0, 2, [UIntPtr]::Zero)
    }
}
function Open-TestPanel([string]$Name, [byte[]]$Keys) {
    Wait-DesktopState 'foreground settings' { [AtriumVerify.Desktop]::GetForegroundWindow() -eq $SettingsWindow }
    Send-DesktopShortcut $Keys
    Wait-DesktopState "visible $Name" {
        $window = [AtriumVerify.Desktop]::FindWindow('AtriumSurface', "Atrium $Name")
        [AtriumVerify.Desktop]::IsWindowVisible($window)
    }
    $window = [AtriumVerify.Desktop]::FindWindow('AtriumSurface', "Atrium $Name")
    [uint32]$owner = 0
    [void][AtriumVerify.Desktop]::GetWindowThreadProcessId($window, [ref]$owner)
    if ($owner -ne $CoreId) { throw "$Name belongs to a different process." }
    $window
}
function Test-PanelShortcut([string]$Name, [byte[]]$Keys) {
    $panel = Open-TestPanel $Name $Keys
    Wait-DesktopState "$Name keyboard focus" { [AtriumVerify.Desktop]::GetForegroundWindow() -eq $panel }
    # Exercise the focused search field. First Escape clears the query, second closes.
    Send-DesktopShortcut @(0x41)
    Start-Sleep -Milliseconds 350
    Send-DesktopShortcut @(0x1b)
    Start-Sleep -Milliseconds 220
    if ([AtriumVerify.Desktop]::GetForegroundWindow() -ne $panel) { throw "Cycle $i lost $Name focus while clearing the search." }
    Send-DesktopShortcut @(0x1b) # Escape
    Wait-DesktopState "$Name dismissal" { ![AtriumVerify.Desktop]::IsWindowVisible($panel) }
    Wait-DesktopState "focus restoration after $Name" { [AtriumVerify.Desktop]::GetForegroundWindow() -eq $SettingsWindow }
}
function Invoke-DesktopClick([IntPtr]$Target, [int]$X, [int]$Y) {
    $xy = ([long]$Y -shl 32) -bor ($X -band 0xffffffffL)
    if (![AtriumVerify.Desktop]::SetCursorPos($X, $Y)) { throw 'Cannot move the test pointer.' }
    $hit = [AtriumVerify.Desktop]::GetAncestor([AtriumVerify.Desktop]::WindowFromPoint($xy), 2)
    if ($hit -ne $Target) { throw "Click at ($X,$Y) hit $hit instead of $Target." }
    [AtriumVerify.Desktop]::mouse_event(6, 0, 0, 0, [UIntPtr]::Zero)
}
$previousDpi = [AtriumVerify.Desktop]::SetThreadDpiAwarenessContext([IntPtr](-4))
$region = [AtriumVerify.Desktop]::CreateRectRgn(0, 0, 0, 0)
try {
    $warmup = if ($RecoveryDirectory) { 5 } else { 0 }
    for ($i = 1; $i -le $Cycles + $warmup; $i++) {
        Test-PanelShortcut Spotlight @(0x12, 0x20) # Alt+Space
        Test-PanelShortcut Sidebar @(0x11, 0x12, 0x56) # Ctrl+Alt+V
        $sheet = Open-TestPanel Launchpad @(0x12, 0x4c) # Alt+L
        if ([AtriumVerify.Desktop]::GetWindowRgn($sheet, $region) -eq 1) { throw 'Launchpad reopened with an empty hit region.' }
        $bounds = [AtriumVerify.Desktop+Rect]::new()
        if (![AtriumVerify.Desktop]::GetWindowRect($sheet, [ref]$bounds)) { throw 'Missing Launchpad bounds.' }
        # The empty margin on the full-screen sheet dismisses it.
        Invoke-DesktopClick $sheet ($bounds.Left + 12) ($bounds.Bottom - 12)
        Wait-DesktopState 'Launchpad dismissal' { ![AtriumVerify.Desktop]::IsWindowVisible($sheet) }
        if ([AtriumVerify.Desktop]::GetWindowRgn($sheet, $region) -ne 1) { throw 'Closed Launchpad retained its hit region.' }
        Wait-DesktopState 'focus restoration' { [AtriumVerify.Desktop]::GetForegroundWindow() -eq $SettingsWindow }
        $completed = $i - $warmup
        if ($RecoveryDirectory -and $completed -ge 0 -and ($completed % 20 -eq 0 -or $completed -eq $Cycles)) {
            # Sample the same process with all panels closed, including after warm-up.
            $path = Join-Path $RecoveryDirectory "core-$completed.json"
            & "$PSScriptRoot/../measure-desktop.ps1" -ProcessId $CoreId -Scenario "closed-$completed" -Samples 6 -IntervalSeconds 5 -OutputPath $path
            $sample = Get-Content -LiteralPath $path -Raw | ConvertFrom-Json
            $sample.median | Select-Object @{n='cycles'; e={ $completed }}, * -ExcludeProperty elapsedMs |
                Export-Csv -NoTypeInformation -LiteralPath (Join-Path $RecoveryDirectory 'recovery.csv') -Append:($completed -ne 0)
        }
    }

    $root = [System.Windows.Automation.AutomationElement]::FromHandle($SettingsWindow)
    $condition = [System.Windows.Automation.AndCondition]::new(
        [System.Windows.Automation.PropertyCondition]::new([System.Windows.Automation.AutomationElement]::AutomationIdProperty, 'ClockSecondsSwitch'),
        [System.Windows.Automation.PropertyCondition]::new([System.Windows.Automation.AutomationElement]::IsTogglePatternAvailableProperty, $true))
    $toggle = $root.FindFirst([System.Windows.Automation.TreeScope]::Descendants, $condition)
    if (!$toggle) { throw 'Clock switch not found.' }
    if ($toggle.Current.IsOffscreen) {
        # Narrow layouts put the inspector below the preview.
        $parent = $toggle
        $scroll = $null
        while ($parent = [System.Windows.Automation.TreeWalker]::RawViewWalker.GetParent($parent)) {
            if ($parent.TryGetCurrentPattern([System.Windows.Automation.ScrollPattern]::Pattern, [ref]$scroll) -and $scroll.Current.VerticallyScrollable) {
                $scroll.SetScrollPercent(-1, 100)
                break
            }
        }
        Wait-DesktopState 'clock switch in view' { !$toggle.Current.IsOffscreen }
    }
    $box = $toggle.Current.BoundingRectangle
    $x = [int]($box.Left + $box.Width / 2)
    $y = [int]($box.Top + $box.Height / 2)
    Invoke-DesktopClick $SettingsWindow $x $y
    Write-Host "Desktop input: $Cycles Spotlight, Sidebar and Launchpad cycles, clock switch clicked at ($x,$y)."
} finally {
    [void][AtriumVerify.Desktop]::DeleteObject($region)
    [void][AtriumVerify.Desktop]::SetThreadDpiAwarenessContext($previousDpi)
}
