param(
    [Parameter(Mandatory)][string]$GuiLoader,
    [Parameter(Mandatory)][string]$CliLoader,
    [Parameter(Mandatory)][string]$TestHost
)
$ErrorActionPreference = 'Stop'

Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class LoaderGuiSmoke {
    [StructLayout(LayoutKind.Sequential)]
    private struct ListViewItem {
        public uint Mask;
        public int Item;
        public int SubItem;
        public uint State;
        public uint StateMask;
        public IntPtr Text;
        public int TextCapacity;
        public int Image;
        public IntPtr Param;
        public int Indent;
        public int Group;
        public uint ColumnCount;
        public IntPtr Columns;
        public IntPtr ColumnFormats;
        public int GroupIndex;
    }
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr GetDlgItem(IntPtr parent,int id);
    [DllImport("user32.dll")] public static extern IntPtr SendMessage(IntPtr hwnd,uint message,IntPtr wparam,IntPtr lparam);
    [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr hwnd,uint message,IntPtr wparam,IntPtr lparam);
    [DllImport("user32.dll")] public static extern bool IsWindowEnabled(IntPtr hwnd);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hwnd,out uint pid);
    [DllImport("kernel32.dll")] private static extern IntPtr OpenProcess(uint access,bool inherit,uint pid);
    [DllImport("kernel32.dll")] private static extern IntPtr VirtualAllocEx(IntPtr process,IntPtr address,IntPtr size,uint type,uint protect);
    [DllImport("kernel32.dll")] private static extern bool VirtualFreeEx(IntPtr process,IntPtr address,IntPtr size,uint type);
    [DllImport("kernel32.dll")] private static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32.dll")] private static extern bool WriteProcessMemory(IntPtr process,IntPtr address,byte[] data,IntPtr size,out IntPtr written);
    [DllImport("kernel32.dll")] private static extern bool ReadProcessMemory(IntPtr process,IntPtr address,[Out] byte[] data,IntPtr size,out IntPtr read);
    private static IntPtr OpenListProcess(IntPtr list) {
        uint pid;
        uint thread = GetWindowThreadProcessId(list,out pid);
        if(thread == 0) throw new InvalidOperationException("The GUI list has no process.");
        IntPtr process = OpenProcess(0x0008 | 0x0010 | 0x0020 | 0x0400,false,pid);
        if(process == IntPtr.Zero) throw new InvalidOperationException("Could not inspect the GUI list.");
        return process;
    }
    public static string GetItemText(IntPtr list,int row,int subItem) {
        IntPtr process = OpenListProcess(list);
        IntPtr text = IntPtr.Zero;
        IntPtr remoteItem = IntPtr.Zero;
        try {
            const int capacity = 256;
            text = VirtualAllocEx(process,IntPtr.Zero,new IntPtr(capacity * 2),0x3000,0x04);
            remoteItem = VirtualAllocEx(process,IntPtr.Zero,new IntPtr(Marshal.SizeOf(typeof(ListViewItem))),0x3000,0x04);
            if(text == IntPtr.Zero || remoteItem == IntPtr.Zero) throw new InvalidOperationException("Could not allocate GUI list query data.");
            var item = new ListViewItem { Mask=0x0001, Item=row, SubItem=subItem, Text=text, TextCapacity=capacity };
            IntPtr local = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(ListViewItem)));
            try {
                Marshal.StructureToPtr(item,local,false);
                byte[] bytes = new byte[Marshal.SizeOf(typeof(ListViewItem))];
                Marshal.Copy(local,bytes,0,bytes.Length);
                IntPtr written;
                if(!WriteProcessMemory(process,remoteItem,bytes,new IntPtr(bytes.Length),out written)) throw new InvalidOperationException("Could not query the GUI list item.");
                SendMessage(list,0x1073,new IntPtr(row),remoteItem);
                byte[] textBytes = new byte[capacity * 2];
                IntPtr read;
                if(!ReadProcessMemory(process,text,textBytes,new IntPtr(textBytes.Length),out read)) throw new InvalidOperationException("Could not read the GUI list item.");
                return System.Text.Encoding.Unicode.GetString(textBytes).TrimEnd('\0');
            } finally {
                Marshal.FreeHGlobal(local);
            }
        } finally {
            if(remoteItem != IntPtr.Zero) VirtualFreeEx(process,remoteItem,IntPtr.Zero,0x8000);
            if(text != IntPtr.Zero) VirtualFreeEx(process,text,IntPtr.Zero,0x8000);
            CloseHandle(process);
        }
    }
    public static bool SelectItem(IntPtr list,int row) {
        IntPtr process = OpenListProcess(list);
        IntPtr remoteItem = IntPtr.Zero;
        IntPtr local = IntPtr.Zero;
        try {
            remoteItem = VirtualAllocEx(process,IntPtr.Zero,new IntPtr(Marshal.SizeOf(typeof(ListViewItem))),0x3000,0x04);
            if(remoteItem == IntPtr.Zero) throw new InvalidOperationException("Could not allocate GUI list selection data.");
            var item = new ListViewItem { Mask=0x0008, Item=row, State=0x0003, StateMask=0x0003 };
            local = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(ListViewItem)));
            Marshal.StructureToPtr(item,local,false);
            byte[] bytes = new byte[Marshal.SizeOf(typeof(ListViewItem))];
            Marshal.Copy(local,bytes,0,bytes.Length);
            IntPtr written;
            if(!WriteProcessMemory(process,remoteItem,bytes,new IntPtr(bytes.Length),out written)) return false;
            SendMessage(list,0x102b,new IntPtr(row),remoteItem);
            return true;
        } finally {
            if(local != IntPtr.Zero) Marshal.FreeHGlobal(local);
            if(remoteItem != IntPtr.Zero) VirtualFreeEx(process,remoteItem,IntPtr.Zero,0x8000);
            CloseHandle(process);
        }
    }
}
'@

function Wait-Until {
    param([scriptblock]$Condition,[string]$Failure)
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while($clock.Elapsed.TotalSeconds -lt 12) {
        if(& $Condition) { return }
        Start-Sleep -Milliseconds 60
    }
    throw $Failure
}

function Send-ButtonClick {
    param([IntPtr]$Window,[int]$Id)
    $button = [LoaderGuiSmoke]::GetDlgItem($Window,$Id)
    if($button -eq [IntPtr]::Zero) { throw "Button $Id was not created." }
    if(-not [LoaderGuiSmoke]::PostMessage($Window,0x0111,[IntPtr]$Id,$button)) {
        throw "Could not click button $Id."
    }
}

$hostProcess = Start-Process -FilePath $TestHost -PassThru
$guiProcess = $null
try {
    Wait-Until {
        $hostProcess.Refresh()
        $hostProcess.MainWindowHandle -ne [IntPtr]::Zero
    } 'The VIctory test host did not start.'

    $guiProcess = Start-Process -FilePath $GuiLoader -PassThru
    Wait-Until {
        $guiProcess.Refresh()
        $guiProcess.MainWindowHandle -ne [IntPtr]::Zero
    } 'The GUI loader window did not start.'
    $guiWindow = $guiProcess.MainWindowHandle

    $list = [LoaderGuiSmoke]::GetDlgItem($guiWindow,100)
    Wait-Until {
        [LoaderGuiSmoke]::SendMessage($list,0x1004,[IntPtr]::Zero,[IntPtr]::Zero).ToInt32() -ge 1
    } 'The GUI loader did not list any VIctory window.'
    $hostRow = -1
    $selectionClock = [Diagnostics.Stopwatch]::StartNew()
    while($hostRow -lt 0 -and $selectionClock.Elapsed.TotalSeconds -lt 8) {
        $rows = [LoaderGuiSmoke]::SendMessage($list,0x1004,[IntPtr]::Zero,[IntPtr]::Zero).ToInt32()
        for($row=0;$row -lt $rows;$row++) {
            if([LoaderGuiSmoke]::GetItemText($list,$row,0) -eq [string]$hostProcess.Id) {
                $hostRow=$row
                break
            }
        }
        if($hostRow -lt 0) { Start-Sleep -Milliseconds 100 }
    }
    if($hostRow -lt 0) { throw 'The GUI loader did not list the test window PID.' }
    if(-not [LoaderGuiSmoke]::SelectItem($list,$hostRow)) { throw 'Could not select the VIctory test window.' }
    Wait-Until {
        [LoaderGuiSmoke]::IsWindowEnabled([LoaderGuiSmoke]::GetDlgItem($guiWindow,102))
    } 'Selecting the game did not enable the injection button.'

    Send-ButtonClick $guiWindow 102
    Wait-Until {
        $modules = Get-Process -Id $hostProcess.Id -Module -ErrorAction SilentlyContinue
        $modules.ModuleName -contains 'squirtlesviper.dll'
    } 'squirtlesviper was not loaded.'
    Wait-Until {
        [LoaderGuiSmoke]::IsWindowEnabled([LoaderGuiSmoke]::GetDlgItem($guiWindow,103))
    } 'The GUI loader did not enable the unload button after injection.'
    Send-ButtonClick $guiWindow 103
    Wait-Until {
        $modules = Get-Process -Id $hostProcess.Id -Module -ErrorAction SilentlyContinue
        -not ($modules.ModuleName -contains 'squirtlesviper.dll')
    } 'The GUI loader did not unload squirtlesviper.'
    Wait-Until {
        [LoaderGuiSmoke]::IsWindowEnabled([LoaderGuiSmoke]::GetDlgItem($guiWindow,102))
    } 'The GUI loader did not re-enable injection after unload.'
} finally {
    if($guiProcess) {
        $guiProcess.Refresh()
        if(-not $guiProcess.HasExited) {
            [void]$guiProcess.CloseMainWindow()
            if(-not $guiProcess.WaitForExit(3000)) { Stop-Process -Id $guiProcess.Id }
        }
    }
    $hostProcess.Refresh()
    if(-not $hostProcess.HasExited) {
        [void]$hostProcess.CloseMainWindow()
        if(-not $hostProcess.WaitForExit(3000)) { Stop-Process -Id $hostProcess.Id }
    }
}
