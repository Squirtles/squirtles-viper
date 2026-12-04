param(
    [Parameter(Mandatory)][string]$Loader,
    [Parameter(Mandatory)][string]$TestHost
)
$ErrorActionPreference = 'Stop'

Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class SquirtlesSmoke {
    private delegate bool EnumWindowsCallback(IntPtr hwnd, IntPtr parameter);
    [StructLayout(LayoutKind.Sequential)]
    public struct WindowRect { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindow(string cls, string title);
    [DllImport("user32.dll")] private static extern bool EnumWindows(EnumWindowsCallback callback, IntPtr parameter);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hwnd);
    [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr hwnd,uint message,IntPtr wparam,IntPtr lparam);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hwnd,out WindowRect rect);
    [DllImport("user32.dll")] private static extern IntPtr SendMessage(IntPtr hwnd,uint message,IntPtr wparam,IntPtr lparam);
    public static IntPtr FindMenu(uint wantedPid) {
        IntPtr result = IntPtr.Zero;
        EnumWindowsCallback callback = delegate(IntPtr hwnd, IntPtr parameter) {
            var cls = new System.Text.StringBuilder(256);
            GetClassName(hwnd, cls, cls.Capacity);
            if (cls.ToString() != "squirtlesviper.Menu") return true;
            uint owner;
            GetWindowThreadProcessId(hwnd, out owner);
            if (owner == wantedPid) { result = hwnd; return false; }
            return true;
        };
        EnumWindows(callback, IntPtr.Zero);
        GC.KeepAlive(callback);
        return result;
    }
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern int GetClassName(IntPtr hwnd,System.Text.StringBuilder name,int capacity);
    public static int HitTest(IntPtr hwnd,int x,int y) {
        int packed = ((y & 0xffff) << 16) | (x & 0xffff);
        return SendMessage(hwnd,0x0084,IntPtr.Zero,new IntPtr(packed)).ToInt32();
    }
}
'@

function Find-TestMenu {
    return [SquirtlesSmoke]::FindMenu([uint32]$hostProcess.Id)
}

function Wait-Until {
    param([scriptblock]$Condition, [string]$Failure)
    $deadline = [Diagnostics.Stopwatch]::StartNew()
    while ($deadline.Elapsed.TotalSeconds -lt 6) {
        if (& $Condition) { return }
        Start-Sleep -Milliseconds 50
    }
    throw $Failure
}

function Toggle-TestMenu {
    $menu = Find-TestMenu
    if ($menu -eq [IntPtr]::Zero -or -not [SquirtlesSmoke]::PostMessage($menu, 0x8001, [IntPtr]::Zero, [IntPtr]::Zero)) {
        throw 'Could not send the test menu toggle.'
    }
}

function Run-Loader {
    & $Loader @args
    if ($LASTEXITCODE -ne 0) { throw "squirtlesviper-cli $args exited $LASTEXITCODE" }
}

$originalLocalAppData = $env:LOCALAPPDATA
$testData = Join-Path ([IO.Path]::GetTempPath()) ('squirtlesviper-smoke-' + [guid]::NewGuid())
$scripts = Join-Path $testData 'squirtlesviper\scripts'
New-Item -ItemType Directory -Path $scripts | Out-Null
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'memory.lua') -Destination $scripts
$env:LOCALAPPDATA = $testData
$hostProcess = $null
try {
    $hostProcess = Start-Process -FilePath $TestHost -PassThru
    Wait-Until {
        $hostProcess.Refresh()
        $hostProcess.MainWindowHandle -ne [IntPtr]::Zero
    } 'The test host did not create its window.'
    Run-Loader attach $hostProcess.Id
    Wait-Until { (Find-TestMenu) -ne [IntPtr]::Zero } 'The DLL did not create its menu.'
    if ([SquirtlesSmoke]::IsWindowVisible((Find-TestMenu))) { throw 'Menu should start hidden.' }
    $logFile = Join-Path $env:LOCALAPPDATA "squirtlesviper\logs\squirtlesviper-$($hostProcess.Id).log"
    Wait-Until {
        (Test-Path -LiteralPath $logFile) -and
        (Get-Content -LiteralPath $logFile -Raw).Contains('squirtlesviper menu initialized.')
    } 'squirtlesviper did not write its startup log.'
    Wait-Until {
        (Get-Content -LiteralPath $logFile -Raw).Contains('Memory API smoke passed')
    } 'Lua memory scan, read, or write did not complete in the test host.'

    Toggle-TestMenu
    Wait-Until { [SquirtlesSmoke]::IsWindowVisible((Find-TestMenu)) } 'The menu did not open.'
    $menu = Find-TestMenu
    $bounds = [SquirtlesSmoke+WindowRect]::new()
    if (-not [SquirtlesSmoke]::GetWindowRect($menu,[ref]$bounds)) { throw 'Could not inspect the menu window.' }
    if ([SquirtlesSmoke]::HitTest($menu,$bounds.Left+80,$bounds.Top+20) -ne 2) {
        throw 'The title area did not enable window dragging.'
    }
    if ([SquirtlesSmoke]::HitTest($menu,$bounds.Left+80,$bounds.Top+100) -ne 1) {
        throw 'The menu body should remain available to mouse controls.'
    }
    Toggle-TestMenu
    Wait-Until { -not [SquirtlesSmoke]::IsWindowVisible((Find-TestMenu)) } 'The menu did not close.'
    Toggle-TestMenu
    Wait-Until { [SquirtlesSmoke]::IsWindowVisible((Find-TestMenu)) } 'The menu did not reopen.'
    Toggle-TestMenu
    Wait-Until { -not [SquirtlesSmoke]::IsWindowVisible((Find-TestMenu)) } 'The menu did not close after reopening.'
    Run-Loader detach $hostProcess.Id
    Wait-Until { (Find-TestMenu) -eq [IntPtr]::Zero } 'Detach did not destroy the menu.'
    Wait-Until {
        (Get-Content -LiteralPath $logFile -Raw).Contains('Native runtime stopped.')
    } 'squirtlesviper did not flush its shutdown log.'

    Run-Loader attach $hostProcess.Id
    Run-Loader detach $hostProcess.Id
    $hostProcess.Refresh()
    if ($hostProcess.HasExited) { throw 'The test host exited during detach.' }
} finally {
    $env:LOCALAPPDATA = $originalLocalAppData
    if ($hostProcess) {
        $hostProcess.Refresh()
        if (-not $hostProcess.HasExited) {
            [void]$hostProcess.CloseMainWindow()
            if (-not $hostProcess.WaitForExit(3000)) { Stop-Process -Id $hostProcess.Id }
        }
    }
    $resolved = (Resolve-Path -LiteralPath $testData).Path
    if ([IO.Path]::GetDirectoryName($resolved) -eq [IO.Path]::GetTempPath().TrimEnd('\')) {
        Remove-Item -LiteralPath $resolved -Recurse -ErrorAction SilentlyContinue
    }
}
