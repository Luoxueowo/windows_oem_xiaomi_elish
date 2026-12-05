param(
    [Parameter(Position = 0)]
    [ValidateSet("toggle", "on", "off", "set", "status")]
    [string]$Action = "toggle",

    [Parameter(Position = 1)]
    [ValidateRange(0, 255)]
    [int]$Level = 128
)

$ErrorActionPreference = "Stop"

# Ensure kernel driver service is running
$svc = Get-Service -Name "elish-torch" -ErrorAction SilentlyContinue
if (-not $svc) {
    throw "未安装 elish-torch 驱动，请先运行 build-all.ps1 与 install-all.ps1 安装 ROOT\ELISH_TORCH 设备与驱动。"
}
if ($svc.Status -ne "Running") {
    Start-Service -Name $svc.Name
}

$cs = @"
using System;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

public static class ElishTorchNative {
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern SafeFileHandle CreateFile(
        string lpFileName, uint dwDesiredAccess, uint dwShareMode,
        IntPtr lpSecurityAttributes, uint dwCreationDisposition,
        uint dwFlagsAndAttributes, IntPtr hTemplateFile);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool DeviceIoControl(
        SafeFileHandle hDevice, uint dwIoControlCode,
        byte[] lpInBuffer, uint nInBufferSize,
        byte[] lpOutBuffer, uint nOutBufferSize,
        out uint lpBytesReturned, IntPtr lpOverlapped);
}
"@
Add-Type -TypeDefinition $cs -ErrorAction SilentlyContinue | Out-Null

$h = [ElishTorchNative]::CreateFile("\\.\ElishTorch", [Convert]::ToUInt32("C0000000", 16), 3, [IntPtr]::Zero, 3, 0, [IntPtr]::Zero)
if ($h.IsInvalid) {
    throw "打开 \\.\ElishTorch 失败，错误码: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
}

try {
    $IOCTL_STATUS = [uint32]0x00222000
    $IOCTL_SET    = [uint32]0x00222004
    $IOCTL_ON     = [uint32]0x00222008
    $IOCTL_OFF    = [uint32]0x0022200C
    $IOCTL_TOGGLE = [uint32]0x00222010

    $out = New-Object byte[] 16
    $ret = [uint32]0

    if ($Action -eq "on") {
        $inBuf = [byte[]]@([byte]$Level)
        if (-not [ElishTorchNative]::DeviceIoControl($h, $IOCTL_ON, $inBuf, 1, $out, 16, [ref]$ret, [IntPtr]::Zero)) {
            throw "开启手电筒失败，错误码: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
        }
    } elseif ($Action -eq "off") {
        if (-not [ElishTorchNative]::DeviceIoControl($h, $IOCTL_OFF, $null, 0, $out, 16, [ref]$ret, [IntPtr]::Zero)) {
            throw "关闭手电筒失败，错误码: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
        }
    } elseif ($Action -eq "set") {
        $inBuf = [byte[]]@([byte]$Level)
        if (-not [ElishTorchNative]::DeviceIoControl($h, $IOCTL_SET, $inBuf, 1, $out, 16, [ref]$ret, [IntPtr]::Zero)) {
            throw "设置手电筒亮度失败，错误码: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
        }
    } elseif ($Action -eq "toggle") {
        $inBuf = [byte[]]@([byte]$Level)
        if (-not [ElishTorchNative]::DeviceIoControl($h, $IOCTL_TOGGLE, $inBuf, 1, $out, 16, [ref]$ret, [IntPtr]::Zero)) {
            throw "切换手电筒失败，错误码: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
        }
    } else {
        if (-not [ElishTorchNative]::DeviceIoControl($h, $IOCTL_STATUS, $null, 0, $out, 16, [ref]$ret, [IntPtr]::Zero)) {
            throw "读取手电筒状态失败，错误码: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
        }
    }

    $type      = $out[0]
    $subtype   = $out[1]
    $modEn     = $out[2]
    $chanEn    = $out[3]
    $itarget   = $out[4]
    $ires      = $out[5]
    $status1   = $out[6]
    $apidOk    = $out[7]
    $enabled   = $out[8] -ne 0
    $bright    = $out[9]
    $currentMa = [BitConverter]::ToUInt32($out, 12)

    $stateText = if ($enabled) { "开启" } else { "关闭" }
    $color = if ($enabled) { "Green" } else { "Yellow" }
    Write-Host ("手电筒状态: {0} | 亮度: {1}/255 | 电流: {2} mA" -f $stateText, $bright, $currentMa) -ForegroundColor $color
    Write-Host ("PM8150L (0x05D3) 寄存器 -> APID_OK={0} TYPE=0x{1:X2} SUBTYPE=0x{2:X2} MOD_EN=0x{3:X2} CHAN_EN=0x{4:X2} ITARG=0x{5:X2} IRES=0x{6:X2} STS1=0x{7:X2}" -f `
        $apidOk, $type, $subtype, $modEn, $chanEn, $itarget, $ires, $status1) -ForegroundColor DarkGray
} finally {
    $h.Dispose()
}
