param([Parameter(Mandatory)][string]$Binary)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms
Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class WindowBounds {
    [StructLayout(LayoutKind.Sequential)] public struct Rect { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)] public struct Point { public int X,Y; }
    [DllImport("user32")] public static extern IntPtr SetThreadDpiAwarenessContext(IntPtr context);
    [DllImport("user32")] public static extern bool ShowWindow(IntPtr window, int command);
    [DllImport("user32")] public static extern bool SetWindowPos(IntPtr window, IntPtr after, int x, int y, int w, int h, uint flags);
    [DllImport("user32")] public static extern bool GetClientRect(IntPtr window, out Rect rect);
    [DllImport("user32")] public static extern bool GetWindowRect(IntPtr window, out Rect rect);
    [DllImport("user32", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindowEx(IntPtr parent, IntPtr after, string className, string title);
    [DllImport("user32")] public static extern bool ClientToScreen(IntPtr window, ref Point point);
}
'@
$previous = [WindowBounds]::SetThreadDpiAwarenessContext([IntPtr](-4))
$app = Start-Process -FilePath (Resolve-Path $Binary) -ArgumentList '--no-auto-import' -WorkingDirectory (Split-Path (Resolve-Path $Binary)) -PassThru
try {
    $deadline = [DateTime]::UtcNow.AddSeconds(30)
    do {
        Start-Sleep -Milliseconds 200
        $app.Refresh()
        $hwnd = $app.MainWindowHandle
    } until ($hwnd -ne 0 -or $app.HasExited -or [DateTime]::UtcNow -gt $deadline)
    if ($hwnd -eq 0) { throw 'Candidate window failed to open' }
    foreach ($screen in [Windows.Forms.Screen]::AllScreens) {
        $work = $screen.WorkingArea
        [void][WindowBounds]::ShowWindow($hwnd, 9)
        [void][WindowBounds]::SetWindowPos($hwnd, [IntPtr]::Zero, $work.X + 40, $work.Y + 40, 900, 600, 4)
        $before = New-Object WindowBounds+Rect
        if (![WindowBounds]::GetWindowRect($hwnd, [ref]$before)) { throw 'Cannot measure normal window' }
        $expected = [Drawing.Rectangle]::FromLTRB($before.Left,$before.Top,$before.Right,$before.Bottom)
        [void][WindowBounds]::ShowWindow($hwnd, 3)
        Start-Sleep -Milliseconds 500
        $rect = New-Object WindowBounds+Rect
        $origin = New-Object WindowBounds+Point
        if (![WindowBounds]::GetClientRect($hwnd,[ref]$rect) -or ![WindowBounds]::ClientToScreen($hwnd,[ref]$origin)) { throw 'Cannot measure candidate' }
        $actual = [Drawing.Rectangle]::new($origin.X,$origin.Y,$rect.Right,$rect.Bottom)
        Write-Output "$($screen.DeviceName) client=$actual work=$work"
        if ($actual -ne $work) { throw 'Maximized client differs from monitor work area' }
        $widget = [WindowBounds]::FindWindowEx($hwnd, [IntPtr]::Zero, 'webview_widget', $null)
        foreach ($window in @($hwnd, $widget)) {
            if (![WindowBounds]::GetWindowRect($window, [ref]$rect)) { throw 'Cannot measure window bounds' }
            $bounds = [Drawing.Rectangle]::FromLTRB($rect.Left,$rect.Top,$rect.Right,$rect.Bottom)
            if ($bounds -ne $work) { throw "Maximized bounds $bounds differ from $work" }
        }
        [void][WindowBounds]::ShowWindow($hwnd, 9)
        if (![WindowBounds]::GetWindowRect($hwnd, [ref]$rect)) { throw 'Cannot measure restored window' }
        $restored = [Drawing.Rectangle]::FromLTRB($rect.Left,$rect.Top,$rect.Right,$rect.Bottom)
        if ($restored -ne $expected) { throw "Restored bounds $restored differ from $expected" }
    }
} finally {
    if (!$app.HasExited) { [void]$app.CloseMainWindow(); if (!$app.WaitForExit(5000)) { $app.Kill() } }
    [void][WindowBounds]::SetThreadDpiAwarenessContext($previous)
}
