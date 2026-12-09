<#
.SYNOPSIS
    Xiaomi Pad 5 Pro (elish) Android A/B 槽位 successful_boot 标记工具
.DESCRIPTION
    读取 UFS GPT 分区表中的 boot_a / boot_b 属性（Priority / Active / TriesRemaining / Successful / Unbootable），
    并在确认 GPT CRC32 校验无误后，将当前活动槽位的 successful_boot（Bit 54）置 1，
    防止连续重启或强制长按电源键关机后 ABL 将 tries_remaining 扣减至 0 而自动回退到 boot_a 或 fastboot。
.PARAMETER MarkSuccessful
    将活动槽位（或 -Slot 指定槽位）的 GPT 属性标记为 successful_boot = 1 并重算主/备 GPT CRC32。
.PARAMETER Slot
    手动指定要标记的槽位（a 或 b）。未指定时自动选择当前 Active=1 的槽位。
.EXAMPLE
    .\elish-ab-slot.ps1
    仅以只读模式查看 boot_a / boot_b 当前槽位状态与剩余启动次数。
.EXAMPLE
    .\elish-ab-slot.ps1 -MarkSuccessful
    将当前活动槽位（如 boot_b）标记为 successful_boot = 1（一次写入后永久生效）。
#>

[CmdletBinding()]
param(
    [switch]$MarkSuccessful,
    [ValidateSet('a', 'b')]
    [string]$Slot
)

$ErrorActionPreference = 'Stop'

$isAdmin = ([Security.Principal.WindowsPrincipal] [Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator
)
if (-not $isAdmin) {
    Write-Error "请以管理员身份运行 PowerShell 后再执行本脚本。"
    exit 1
}

Add-Type -TypeDefinition @"
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

public static class ElishGptHelper
{
    private const uint GENERIC_READ = 0x80000000;
    private const uint GENERIC_WRITE = 0x40000000;
    private const uint FILE_SHARE_READ = 0x00000001;
    private const uint FILE_SHARE_WRITE = 0x00000002;
    private const uint OPEN_EXISTING = 3;
    private const uint FILE_FLAG_NO_BUFFERING = 0x20000000;
    private const uint FILE_FLAG_WRITE_THROUGH = 0x80000000;
    private const uint IOCTL_DISK_GET_DRIVE_GEOMETRY_EX = 0x000700A0;
    private const uint FSCTL_ALLOW_EXTENDED_DASD_IO = 0x00090083;

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern SafeFileHandle CreateFile(
        string lpFileName, uint dwDesiredAccess, uint dwShareMode,
        IntPtr lpSecurityAttributes, uint dwCreationDisposition,
        uint dwFlagsAndAttributes, IntPtr hTemplateFile);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool DeviceIoControl(
        SafeFileHandle hDevice, uint dwIoControlCode,
        IntPtr lpInBuffer, uint nInBufferSize,
        byte[] lpOutBuffer, uint nOutBufferSize,
        out uint lpBytesReturned, IntPtr lpOverlapped);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool SetFilePointerEx(
        SafeFileHandle hFile, long liDistanceToMove, out long lpNewFilePointer, uint dwMoveMethod);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool ReadFile(
        SafeFileHandle hFile, byte[] lpBuffer, uint nNumberOfBytesToRead,
        out uint lpNumberOfBytesRead, IntPtr lpOverlapped);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool WriteFile(
        SafeFileHandle hFile, byte[] lpBuffer, uint nNumberOfBytesToWrite,
        out uint lpNumberOfBytesWritten, IntPtr lpOverlapped);

    private static readonly uint[] CrcTable = BuildCrcTable();
    private static uint[] BuildCrcTable()
    {
        var table = new uint[256];
        for (uint i = 0; i < 256; i++)
        {
            uint c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) != 0 ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        return table;
    }

    public static uint Crc32(byte[] data, int offset, int length)
    {
        uint c = 0xFFFFFFFFu;
        for (int i = 0; i < length; i++)
            c = CrcTable[(c ^ data[offset + i]) & 0xFF] ^ (c >> 8);
        return c ^ 0xFFFFFFFFu;
    }

    public static SafeFileHandle OpenDisk(int diskNum, bool writable)
    {
        string path = @"\\.\PhysicalDrive" + diskNum;
        uint access = writable ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ;
        uint flags = FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH;
        var h = CreateFile(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE, IntPtr.Zero, OPEN_EXISTING, flags, IntPtr.Zero);
        if (h.IsInvalid)
        {
            int err = Marshal.GetLastWin32Error();
            throw new IOException("Cannot open " + path + " (Win32=" + err + ")");
        }
        uint dummy;
        DeviceIoControl(h, FSCTL_ALLOW_EXTENDED_DASD_IO, IntPtr.Zero, 0, null, 0, out dummy, IntPtr.Zero);
        return h;
    }

    public static uint GetSectorSize(SafeFileHandle h)
    {
        byte[] buf = new byte[64];
        uint ret;
        if (!DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, IntPtr.Zero, 0, buf, (uint)buf.Length, out ret, IntPtr.Zero))
            throw new IOException("IOCTL_DISK_GET_DRIVE_GEOMETRY_EX failed (Win32=" + Marshal.GetLastWin32Error() + ")");
        // DISK_GEOMETRY_EX -> Geometry (24 bytes): BytesPerSector at offset 20
        return BitConverter.ToUInt32(buf, 20);
    }

    public static byte[] ReadAligned(SafeFileHandle h, long byteOffset, int byteCount)
    {
        long newPos;
        if (!SetFilePointerEx(h, byteOffset, out newPos, 0))
            throw new IOException("SetFilePointerEx failed (Win32=" + Marshal.GetLastWin32Error() + ")");
        byte[] buf = new byte[byteCount];
        uint read;
        if (!ReadFile(h, buf, (uint)byteCount, out read, IntPtr.Zero) || read != byteCount)
            throw new IOException("ReadFile failed (Win32=" + Marshal.GetLastWin32Error() + ", read=" + read + ")");
        return buf;
    }

    public static void WriteAligned(SafeFileHandle h, long byteOffset, byte[] data)
    {
        long newPos;
        if (!SetFilePointerEx(h, byteOffset, out newPos, 0))
            throw new IOException("SetFilePointerEx failed (Win32=" + Marshal.GetLastWin32Error() + ")");
        uint written;
        if (!WriteFile(h, data, (uint)data.Length, out written, IntPtr.Zero) || written != data.Length)
            throw new IOException("WriteFile failed (Win32=" + Marshal.GetLastWin32Error() + ", written=" + written + ")");
    }
}
"@

function Parse-GptHeader {
    param([byte[]]$Sector)
    $sig = [System.Text.Encoding]::ASCII.GetString($Sector, 0, 8)
    if ($sig -ne "EFI PART") { return $null }
    $hdrSize = [BitConverter]::ToUInt32($Sector, 12)
    if ($hdrSize -lt 92 -or $hdrSize -gt $Sector.Length) { return $null }
    $storedCrc = [BitConverter]::ToUInt32($Sector, 16)
    $copy = [byte[]]$Sector.Clone()
    [Array]::Clear($copy, 16, 4)
    $calcCrc = [ElishGptHelper]::Crc32($copy, 0, [int]$hdrSize)
    if ($storedCrc -ne $calcCrc) { return $null }
    return [pscustomobject]@{
        HeaderSize     = $hdrSize
        MyLBA          = [BitConverter]::ToUInt64($Sector, 24)
        AlternateLBA   = [BitConverter]::ToUInt64($Sector, 32)
        EntryLBA       = [BitConverter]::ToUInt64($Sector, 72)
        EntryCount     = [BitConverter]::ToUInt32($Sector, 80)
        EntrySize      = [BitConverter]::ToUInt32($Sector, 84)
        EntryArrayCRC  = [BitConverter]::ToUInt32($Sector, 88)
    }
}

function Decode-AbAttrs {
    param([uint64]$Attr)
    $prio = [int](($Attr -shr 48) -band 0x3)
    $active = [bool](($Attr -shr 50) -band 0x1)
    $tries = [int](($Attr -shr 51) -band 0x7)
    $succ = [bool](($Attr -shr 54) -band 0x1)
    $unboot = [bool](($Attr -shr 55) -band 0x1)
    return [pscustomobject]@{
        Raw        = $Attr
        Priority   = $prio
        Active     = $active
        Tries      = $tries
        Successful = $succ
        Unbootable = $unboot
    }
}

$targetDisk = $null
$targetHdr = $null
$targetSecSize = 0
$targetEntries = $null
$targetEntryBytes = 0
$slots = @{}

$disks = Get-Disk | Sort-Object Number
foreach ($d in $disks) {
    $h = $null
    try {
        $h = [ElishGptHelper]::OpenDisk($d.Number, $false)
        $secSize = [ElishGptHelper]::GetSectorSize($h)
        $lba1 = [ElishGptHelper]::ReadAligned($h, [int64]$secSize, [int]$secSize)
        $hdr = Parse-GptHeader -Sector $lba1
        if (-not $hdr) { continue }

        $rawEntryBytes = [int]($hdr.EntryCount * $hdr.EntrySize)
        $alignedEntryBytes = [int]([Math]::Ceiling($rawEntryBytes / [double]$secSize) * $secSize)
        $entriesBuf = [ElishGptHelper]::ReadAligned($h, [int64]($hdr.EntryLBA * $secSize), $alignedEntryBytes)
        $calcArrCrc = [ElishGptHelper]::Crc32($entriesBuf, 0, $rawEntryBytes)
        if ($calcArrCrc -ne $hdr.EntryArrayCRC) { continue }

        $found = @{}
        for ($i = 0; $i -lt $hdr.EntryCount; $i++) {
            $off = $i * [int]$hdr.EntrySize
            $nameRaw = [System.Text.Encoding]::Unicode.GetString($entriesBuf, $off + 56, 72)
            $name = $nameRaw.Split([char]0)[0]
            if ($name -eq 'boot_a' -or $name -eq 'boot_b') {
                $attr = [BitConverter]::ToUInt64($entriesBuf, $off + 48)
                $found[$name] = [pscustomobject]@{
                    Name   = $name
                    Index  = $i
                    Offset = $off
                    Info   = Decode-AbAttrs -Attr $attr
                }
            }
        }

        if ($found.ContainsKey('boot_a') -and $found.ContainsKey('boot_b')) {
            $targetDisk = $d.Number
            $targetHdr = $hdr
            $targetSecSize = [int]$secSize
            $targetEntries = $entriesBuf
            $targetEntryBytes = $rawEntryBytes
            $slots = $found
            break
        }
    } catch {
        # 跳过不可读磁盘
    } finally {
        if ($h) { $h.Dispose() }
    }
}

if ($null -eq $targetDisk) {
    Write-Error "未在任何物理磁盘的合法 GPT 中找到 boot_a / boot_b 分区。"
    exit 1
}

Write-Host ("已定位 UFS GPT: PhysicalDrive{0} (Sector={1}B, AlternateLBA={2})" -f $targetDisk, $targetSecSize, $targetHdr.AlternateLBA) -ForegroundColor Cyan
foreach ($k in @('boot_a', 'boot_b')) {
    $s = $slots[$k]
    $i = $s.Info
    Write-Host ("  {0}: Active={1,-5} Priority={2} TriesRemaining={3} Successful={4,-5} Unbootable={5,-5} (Raw=0x{6:X16})" -f `
        $k, $i.Active, $i.Priority, $i.Tries, $i.Successful, $i.Unbootable, $i.Raw)
}

if (-not $MarkSuccessful) {
    Write-Host "`n当前为只读查询模式。如需写入 successful_boot=1，请追加 -MarkSuccessful 参数。" -ForegroundColor Yellow
    exit 0
}

# 确定目标槽位
$chosenName = $null
if ($Slot) {
    $chosenName = "boot_$Slot"
} else {
    if ($slots['boot_a'].Info.Active -and -not $slots['boot_b'].Info.Active) {
        $chosenName = 'boot_a'
    } elseif ($slots['boot_b'].Info.Active -and -not $slots['boot_a'].Info.Active) {
        $chosenName = 'boot_b'
    } elseif ($slots['boot_b'].Info.Priority -ge $slots['boot_a'].Info.Priority) {
        $chosenName = 'boot_b'
    } else {
        $chosenName = 'boot_a'
    }
}

$chosen = $slots[$chosenName]
$info = $chosen.Info
if ($info.Successful -and -not $info.Unbootable -and $info.Tries -gt 0) {
    Write-Host ("`n{0} 已经是 Successful=True 且 TriesRemaining={1}，无需修改。" -f $chosenName, $info.Tries) -ForegroundColor Green
    exit 0
}

# 计算新的 Attributes:
# - Bit 54 (successful_boot) = 1
# - Bit 55 (unbootable) = 0
# - 若 tries_remaining == 0，则重置为 7 (bits 51..53)
[uint64]$newAttr = $info.Raw
$newAttr = $newAttr -bor ([uint64]1 -shl 54)
$newAttr = $newAttr -band (-bnot ([uint64]1 -shl 55))
if ($info.Tries -eq 0) {
    $newAttr = ($newAttr -band (-bnot ([uint64]7 -shl 51))) -bor ([uint64]7 -shl 51)
}

# 写入内存中的 PartitionEntry 缓冲
$attrBytes = [BitConverter]::GetBytes($newAttr)
[Array]::Copy($attrBytes, 0, $targetEntries, $chosen.Offset + 48, 8)
$newArrCrc = [ElishGptHelper]::Crc32($targetEntries, 0, $targetEntryBytes)
$newArrCrcBytes = [BitConverter]::GetBytes($newArrCrc)

$hw = [ElishGptHelper]::OpenDisk($targetDisk, $true)
try {
    # 1. 读取主/备 GPT Header 并校验
    $priHdrSec = [ElishGptHelper]::ReadAligned($hw, [int64]$targetSecSize, $targetSecSize)
    $priHdr = Parse-GptHeader -Sector $priHdrSec
    if (-not $priHdr) { throw "主 GPT Header CRC 校验失败，已中止写入。" }

    $bakHdrSec = [ElishGptHelper]::ReadAligned($hw, [int64]($priHdr.AlternateLBA * $targetSecSize), $targetSecSize)
    $bakHdr = Parse-GptHeader -Sector $bakHdrSec
    if (-not $bakHdr) { throw "备份 GPT Header CRC 校验失败，已中止写入。" }

    # 2. 更新主 GPT Header CRC
    [Array]::Copy($newArrCrcBytes, 0, $priHdrSec, 88, 4)
    [Array]::Clear($priHdrSec, 16, 4)
    $priHdrCrc = [ElishGptHelper]::Crc32($priHdrSec, 0, [int]$priHdr.HeaderSize)
    [Array]::Copy([BitConverter]::GetBytes($priHdrCrc), 0, $priHdrSec, 16, 4)

    # 3. 更新备份 GPT Header CRC
    [Array]::Copy($newArrCrcBytes, 0, $bakHdrSec, 88, 4)
    [Array]::Clear($bakHdrSec, 16, 4)
    $bakHdrCrc = [ElishGptHelper]::Crc32($bakHdrSec, 0, [int]$bakHdr.HeaderSize)
    [Array]::Copy([BitConverter]::GetBytes($bakHdrCrc), 0, $bakHdrSec, 16, 4)

    # 4. 写回主/备分区表与主/备 GPT Header
    [ElishGptHelper]::WriteAligned($hw, [int64]($priHdr.EntryLBA * $targetSecSize), $targetEntries)
    [ElishGptHelper]::WriteAligned($hw, [int64]$targetSecSize, $priHdrSec)

    [ElishGptHelper]::WriteAligned($hw, [int64]($bakHdr.EntryLBA * $targetSecSize), $targetEntries)
    [ElishGptHelper]::WriteAligned($hw, [int64]($priHdr.AlternateLBA * $targetSecSize), $bakHdrSec)
} finally {
    $hw.Dispose()
}

# 5. 回读校验
$hr = [ElishGptHelper]::OpenDisk($targetDisk, $false)
try {
    $vSec = [ElishGptHelper]::ReadAligned($hr, [int64]$targetSecSize, $targetSecSize)
    $vHdr = Parse-GptHeader -Sector $vSec
    $vEntries = [ElishGptHelper]::ReadAligned($hr, [int64]($vHdr.EntryLBA * $targetSecSize), $targetEntries.Length)
    $vArrCrc = [ElishGptHelper]::Crc32($vEntries, 0, $targetEntryBytes)
    if ($vArrCrc -ne $vHdr.EntryArrayCRC) { throw "回读校验失败：PartitionEntryArrayCRC32 不匹配！" }
    $vAttr = [BitConverter]::ToUInt64($vEntries, $chosen.Offset + 48)
    $vInfo = Decode-AbAttrs -Attr $vAttr
    Write-Host ("`n写入并回读校验成功 -> {0}: Active={1} Priority={2} TriesRemaining={3} Successful={4} Unbootable={5} (Raw=0x{6:X16})" -f `
        $chosenName, $vInfo.Active, $vInfo.Priority, $vInfo.Tries, $vInfo.Successful, $vInfo.Unbootable, $vInfo.Raw) -ForegroundColor Green
} finally {
    $hr.Dispose()
}
