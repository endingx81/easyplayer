# Safe cross-process tooltip reader.
# TTM_ENUMTOOLSW/TTM_GETTEXTW take a TOOLINFO* that the RECEIVING process
# dereferences in its own address space. Passing a pointer into this
# PowerShell process therefore crashes the receiver (2026-12-22 incident).
# Correct method: allocate the TOOLINFO + text buffer inside the TARGET
# process (VirtualAllocEx), write/read them with WriteProcessMemory /
# ReadProcessMemory, and only ever send to tooltip windows owned by the
# target PID (GetWindowThreadProcessId filter). Never broadcast to every
# tooltips_class32 window on the desktop.
param([Parameter(Mandatory=$true)][int]$TargetPid)

Add-Type @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

public static class SafeTip {
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc cb, IntPtr lp);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetClassName(IntPtr h, StringBuilder s, int max);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)]
    static extern IntPtr SendMessageTimeout(IntPtr h, uint msg, IntPtr wp, IntPtr lp, uint flags, uint timeout, out IntPtr result);
    [DllImport("kernel32.dll")] static extern IntPtr OpenProcess(uint access, bool inherit, int pid);
    [DllImport("kernel32.dll")] static extern IntPtr VirtualAllocEx(IntPtr proc, IntPtr addr, UIntPtr size, uint allocType, uint protect);
    [DllImport("kernel32.dll")] static extern bool VirtualFreeEx(IntPtr proc, IntPtr addr, UIntPtr size, uint freeType);
    [DllImport("kernel32.dll")] static extern bool WriteProcessMemory(IntPtr proc, IntPtr addr, byte[] buf, int size, out IntPtr written);
    [DllImport("kernel32.dll")] static extern bool ReadProcessMemory(IntPtr proc, IntPtr addr, byte[] buf, int size, out IntPtr read);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
    delegate bool EnumProc(IntPtr h, IntPtr lp);

    [StructLayout(LayoutKind.Sequential)]
    struct RECT { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)]
    struct TOOLINFO {
        public uint cbSize; public uint uFlags; public IntPtr hwnd; public IntPtr uId;
        public RECT rect; public IntPtr hinst; public IntPtr lpszText;
        public IntPtr lParam; public IntPtr lpReserved;
    }

    const uint TTM_GETTOOLCOUNT = 0x040D;
    const uint TTM_GETTEXTW = 0x0438;
    const uint TTM_ENUMTOOLSW = 0x043A;
    const uint SMTO_ABORTIFHUNG = 0x0002;

    static IntPtr Send(IntPtr h, uint msg, IntPtr wp, IntPtr lp) {
        IntPtr result;
        IntPtr ok = SendMessageTimeout(h, msg, wp, lp, SMTO_ABORTIFHUNG, 3000, out result);
        if (ok == IntPtr.Zero) throw new Exception("SendMessageTimeout failed msg=0x" + msg.ToString("X"));
        return result;
    }

    public static string[] Read(int targetPid) {
        var tips = new List<IntPtr>();
        EnumWindows((h, lp) => {
            var sb = new StringBuilder(64);
            GetClassName(h, sb, 64);
            if (sb.ToString() == "tooltips_class32") {
                uint pid; GetWindowThreadProcessId(h, out pid);
                if (pid == (uint)targetPid) tips.Add(h);
            }
            return true;
        }, IntPtr.Zero);
        if (tips.Count == 0) return new string[] { "NO_TOOLTIP_WINDOW_FOR_PID" };

        // PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION
        IntPtr proc = OpenProcess(0x0008 | 0x0010 | 0x0020 | 0x0400, false, targetPid);
        if (proc == IntPtr.Zero) throw new Exception("OpenProcess failed err=" + Marshal.GetLastWin32Error());
        int tiSize = Marshal.SizeOf(typeof(TOOLINFO));
        int textSize = 4096;
        // MEM_COMMIT|MEM_RESERVE, PAGE_READWRITE
        IntPtr remote = VirtualAllocEx(proc, IntPtr.Zero, (UIntPtr)(tiSize + textSize), 0x3000, 0x04);
        if (remote == IntPtr.Zero) { CloseHandle(proc); throw new Exception("VirtualAllocEx failed err=" + Marshal.GetLastWin32Error()); }
        IntPtr remoteTi = remote;
        IntPtr remoteText = (IntPtr)(remote.ToInt64() + tiSize);
        var lines = new List<string>();
        IntPtr writtenDummy;
        try {
            foreach (IntPtr tip in tips) {
                int count = (int)Send(tip, TTM_GETTOOLCOUNT, IntPtr.Zero, IntPtr.Zero);
                lines.Add("tooltipWindow=0x" + tip.ToInt64().ToString("X") + " count=" + count);
                for (int i = 0; i < count; i++) {
                    var ti = new TOOLINFO();
                    ti.cbSize = (uint)tiSize;
                    ti.lpszText = remoteText;
                    byte[] tiBytes = new byte[tiSize];
                    IntPtr local = Marshal.AllocHGlobal(tiSize);
                    try {
                        Marshal.StructureToPtr(ti, local, false);
                        Marshal.Copy(local, tiBytes, 0, tiSize);
                    } finally { Marshal.FreeHGlobal(local); }
                    // zero the text buffer in the target first
                    WriteProcessMemory(proc, remoteText, new byte[textSize], textSize, out writtenDummy);
                    WriteProcessMemory(proc, remoteTi, tiBytes, tiSize, out writtenDummy);
                    Send(tip, TTM_ENUMTOOLSW, (IntPtr)i, remoteTi);
                    ReadProcessMemory(proc, remoteTi, tiBytes, tiSize, out writtenDummy);
                    IntPtr local2 = Marshal.AllocHGlobal(tiSize);
                    TOOLINFO got;
                    try {
                        Marshal.Copy(tiBytes, 0, local2, tiSize);
                        got = (TOOLINFO)Marshal.PtrToStructure(local2, typeof(TOOLINFO));
                    } finally { Marshal.FreeHGlobal(local2); }
                    // ENUMTOOLS may leave lpszText pointing at the tooltip's own
                    // internal string; point it back at our remote buffer so
                    // GETTEXT writes into memory we allocated in the target.
                    got.cbSize = (uint)tiSize;
                    got.lpszText = remoteText;
                    IntPtr local3 = Marshal.AllocHGlobal(tiSize);
                    try {
                        Marshal.StructureToPtr(got, local3, false);
                        Marshal.Copy(local3, tiBytes, 0, tiSize);
                    } finally { Marshal.FreeHGlobal(local3); }
                    WriteProcessMemory(proc, remoteTi, tiBytes, tiSize, out writtenDummy);
                    Send(tip, TTM_GETTEXTW, IntPtr.Zero, remoteTi);
                    byte[] textBytes = new byte[textSize];
                    ReadProcessMemory(proc, remoteText, textBytes, textSize, out writtenDummy);
                    string text = Encoding.Unicode.GetString(textBytes).TrimEnd('\0');
                    int nul = text.IndexOf('\0');
                    if (nul >= 0) text = text.Substring(0, nul);
                    lines.Add("tool[" + i + "] hwnd=0x" + got.hwnd.ToInt64().ToString("X")
                        + " uId=" + got.uId.ToInt64() + " text=[" + text + "]");
                }
            }
        } finally {
            VirtualFreeEx(proc, remote, UIntPtr.Zero, 0x8000); // MEM_RELEASE
            CloseHandle(proc);
        }
        return lines.ToArray();
    }
}
'@

[SafeTip]::Read($TargetPid)
