param(
    [ValidateSet("on", "off", "status")]
    [string]$Action = "status"
)

$ErrorActionPreference = "Stop"

# Ensure kernel service is running
$svc = Get-Service -Name "elish-otg" -ErrorAction SilentlyContinue
if (-not $svc) { $svc = Get-Service -Name "ElishOtg" -ErrorAction SilentlyContinue }
if (-not $svc) {
    throw "未安装 elish-otg 服务，请先运行 install-all.ps1 或按 README.md 复制 elish-otg.sys 并执行 sc create。"
}
if ($svc.Status -ne "Running") {
    Start-Service -Name $svc.Name
}

$cs = @"
using System;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

public static class ElishOtgNative {
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern SafeFileHandle CreateFile(
        string lpFileName, uint dwDesiredAccess, uint dwShareMode,
        IntPtr lpSecurityAttributes, uint dwCreationDisposition,
        uint dwFlagsAndAttributes, IntPtr hTemplateFile);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool DeviceIoControl(
        SafeFileHandle hDevice, uint dwIoControlCode,
        IntPtr lpInBuffer, uint nInBufferSize,
        byte[] lpOutBuffer, uint nOutBufferSize,
        out uint lpBytesReturned, IntPtr lpOverlapped);
}
"@
Add-Type -TypeDefinition $cs -ErrorAction SilentlyContinue | Out-Null

$h = [ElishOtgNative]::CreateFile("\\.\ElishOtg", [Convert]::ToUInt32("C0000000", 16), 3, [IntPtr]::Zero, 3, 0, [IntPtr]::Zero)
if ($h.IsInvalid) {
    throw "打开 \\.\ElishOtg 失败，错误码: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
}

try {
    $IOCTL_STATUS = [uint32]0x00222000
    $IOCTL_ON     = [uint32]0x00222004
    $IOCTL_OFF    = [uint32]0x00222008
    $out = New-Object byte[] 4
    $ret = [uint32]0

    if ($Action -eq "on") {
        if (-not [ElishOtgNative]::DeviceIoControl($h, $IOCTL_ON, [IntPtr]::Zero, 0, $null, 0, [ref]$ret, [IntPtr]::Zero)) {
            $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
            if ($err -eq 170) { throw "检测到当前已接入充电器 (USBIN=1)，为防止倒灌冲突，已拒绝开启 5V OTG！" }
            throw "开启 OTG 失败，错误码: $err"
        }
        Write-Host "已开启 Type-C 5V OTG 供电 (CMD_OTG=1)" -ForegroundColor Green
    } elseif ($Action -eq "off") {
        if (-not [ElishOtgNative]::DeviceIoControl($h, $IOCTL_OFF, [IntPtr]::Zero, 0, $null, 0, [ref]$ret, [IntPtr]::Zero)) {
            throw "关闭 OTG 失败，错误码: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
        }
        Write-Host "已关闭 Type-C 5V OTG 供电 (CMD_OTG=0)" -ForegroundColor Yellow
    }

    if ([ElishOtgNative]::DeviceIoControl($h, $IOCTL_STATUS, [IntPtr]::Zero, 0, $out, 4, [ref]$ret, [IntPtr]::Zero)) {
        $otgOn = ($out[0] -band 1) -ne 0
        $chgIn = ($out[1] -band 0x10) -ne 0
        Write-Host ("当前状态 -> 5V OTG 输出: {0} | 外部充电输入(USBIN): {1}" -f ($(if($otgOn){"开启"}else{"关闭"})), ($(if($chgIn){"已接入"}else{"未接入"})))
    }
} finally {
    $h.Dispose()
}
