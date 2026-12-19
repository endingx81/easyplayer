# Replace the icon of an easyinstall Setup.exe with the app icon.
# easyinstall stamps its own generic icon and appends the payload after the
# stub, so UpdateResource on the whole file would strip the payload.
# This splits stub/payload at the footer offset, updates the stub icon,
# then rejoins with corrected footer offsets. Run after package_dist.ps1,
# then re-zip the Setup.exe. Usage:
#   powershell -File tools\set_installer_icon.ps1 -Exe dist\EasyPlayer_v1.1.8_Setup.exe -Ico easyplayer.ico
param(
    [Parameter(Mandatory = $true)][string]$Exe,
    [Parameter(Mandatory = $true)][string]$Ico
)
$ErrorActionPreference = 'Stop'

Add-Type @"
using System;
using System.IO;
using System.Runtime.InteropServices;
public class IconRes {
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern IntPtr BeginUpdateResource(string p, bool deleteExisting);
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern bool UpdateResource(IntPtr h, IntPtr type, IntPtr name, ushort lang, byte[] data, uint size);
  [DllImport("kernel32.dll", SetLastError=true)]
  static extern bool EndUpdateResource(IntPtr h, bool discard);
  delegate bool EnumNameProc(IntPtr h, IntPtr type, IntPtr name, IntPtr p);
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern IntPtr LoadLibraryEx(string f, IntPtr h, uint flags);
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern bool EnumResourceNames(IntPtr h, IntPtr type, EnumNameProc cb, IntPtr p);
  [DllImport("kernel32.dll")] static extern bool FreeLibrary(IntPtr h);
  static System.Collections.Generic.List<int> IconIds(string exe) {
    var list = new System.Collections.Generic.List<int>();
    IntPtr h = LoadLibraryEx(exe, IntPtr.Zero, 0x2 | 0x20);
    if (h != IntPtr.Zero) {
      EnumResourceNames(h, (IntPtr)3, (hh, ty, n, pp) => {
        long v = n.ToInt64(); if (v < 65536) list.Add((int)v); return true;
      }, IntPtr.Zero);
      FreeLibrary(h);
    }
    return list;
  }

  public static void Replace(string exe, string ico) {
    byte[] ic = File.ReadAllBytes(ico);
    int count = BitConverter.ToUInt16(ic, 4);
    var entries = new System.Collections.Generic.List<byte[]>();
    var datas = new System.Collections.Generic.List<byte[]>();
    for (int i = 0; i < count; i++) {
      int off = 6 + 16 * i;
      uint size = BitConverter.ToUInt32(ic, off + 8);
      uint imgOff = BitConverter.ToUInt32(ic, off + 12);
      byte[] e = new byte[16]; Array.Copy(ic, off, e, 0, 16); entries.Add(e);
      byte[] d = new byte[size]; Array.Copy(ic, imgOff, d, 0, size); datas.Add(d);
    }
    using (var ms = new MemoryStream()) {
      ms.Write(BitConverter.GetBytes((ushort)0), 0, 2);
      ms.Write(BitConverter.GetBytes((ushort)1), 0, 2);
      ms.Write(BitConverter.GetBytes((ushort)count), 0, 2);
      for (int i = 0; i < count; i++) {
        ms.Write(entries[i], 0, 12);
        ms.Write(BitConverter.GetBytes((ushort)(i + 1)), 0, 2);
      }
      byte[] group = ms.ToArray();
      IntPtr h = BeginUpdateResource(exe, false);
      if (h == IntPtr.Zero) throw new Exception("BeginUpdateResource failed " + Marshal.GetLastWin32Error());
      try {
        ushort lang = 0x0412; // easyinstall stub resources are Korean (0x0412)
        for (int i = 0; i < count; i++)
          UpdateResource(h, (IntPtr)3, (IntPtr)(i + 1), lang, datas[i], (uint)datas[i].Length);
        foreach (int id in IconIds(exe))
          if (id > count) UpdateResource(h, (IntPtr)3, (IntPtr)id, lang, null, 0);
        // easyinstall stub carries icon groups 107 and 108
        UpdateResource(h, (IntPtr)14, (IntPtr)107, lang, group, (uint)group.Length);
        UpdateResource(h, (IntPtr)14, (IntPtr)108, lang, group, (uint)group.Length);
      } catch {
        EndUpdateResource(h, true);
        throw;
      }
      if (!EndUpdateResource(h, false))
        throw new Exception("EndUpdateResource failed " + Marshal.GetLastWin32Error());
    }
  }
}
"@

$exePath = (Resolve-Path $Exe).Path
$icoPath = (Resolve-Path $Ico).Path
$footerSize = 40
$magic = [uint64]0x5953414554534E49

$fs = [System.IO.File]::OpenRead($exePath)
try {
    $len = $fs.Length
    $footer = New-Object byte[] $footerSize
    $fs.Position = $len - $footerSize
    [void]$fs.Read($footer, 0, $footerSize)
    if ([BitConverter]::ToUInt64($footer, 0) -ne $magic) { throw "easyinstall footer not found in $exePath" }
    $zipOffset = [BitConverter]::ToUInt64($footer, 8)
    $zipSize   = [BitConverter]::ToUInt64($footer, 16)
    $metaSize  = [BitConverter]::ToUInt32($footer, 32)

    $stubTmp = [System.IO.Path]::GetTempFileName()
    $payloadTmp = [System.IO.Path]::GetTempFileName()
    try {
        $out = [System.IO.File]::Create($stubTmp)
        try { $fs.Position = 0; $buf = New-Object byte[] 1048576; $remain = [int64]$zipOffset
              while ($remain -gt 0) { $n = $fs.Read($buf, 0, [Math]::Min($buf.Length, $remain)); $out.Write($buf, 0, $n); $remain -= $n } }
        finally { $out.Close() }
        $out = [System.IO.File]::Create($payloadTmp)
        try { $fs.Position = [int64]$zipOffset; $remain = [int64]($len - $footerSize - $zipOffset)
              while ($remain -gt 0) { $n = $fs.Read($buf, 0, [Math]::Min($buf.Length, $remain)); $out.Write($buf, 0, $n); $remain -= $n } }
        finally { $out.Close() }
    } finally { $fs.Close() }

    [IconRes]::Replace($stubTmp, $icoPath)
    $newStubLen = (Get-Item $stubTmp).Length

    $newFooter = New-Object byte[] $footerSize
    [Array]::Copy([BitConverter]::GetBytes($magic), 0, $newFooter, 0, 8)
    [Array]::Copy([BitConverter]::GetBytes([uint64]$newStubLen), 0, $newFooter, 8, 8)
    [Array]::Copy([BitConverter]::GetBytes([uint64]$zipSize), 0, $newFooter, 16, 8)
    [Array]::Copy([BitConverter]::GetBytes([uint64]($newStubLen + $zipSize)), 0, $newFooter, 24, 8)
    [Array]::Copy([BitConverter]::GetBytes([uint32]$metaSize), 0, $newFooter, 32, 4)

    $outTmp = [System.IO.Path]::GetTempFileName()
    $out = [System.IO.File]::Create($outTmp)
    try {
        foreach ($part in @($stubTmp, $payloadTmp)) {
            $in = [System.IO.File]::OpenRead($part)
            try { $in.CopyTo($out) } finally { $in.Close() }
        }
        $out.Write($newFooter, 0, $footerSize)
    } finally { $out.Close() }
    Copy-Item $outTmp $exePath -Force
    Remove-Item $stubTmp, $payloadTmp, $outTmp -ErrorAction SilentlyContinue
} finally {
    if ($fs) { $fs.Close() }
}
Write-Host "[icon] $exePath icon replaced with $icoPath"
