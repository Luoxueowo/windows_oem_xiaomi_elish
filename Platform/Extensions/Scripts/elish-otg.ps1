param(
    [ValidateSet("status", "on", "off", "auto", "manual")]
    [string]$Action = "status"
)

$ErrorActionPreference = "Stop"

$svc = Get-Service -Name "elish-otg" -ErrorAction SilentlyContinue
if (-not $svc) { $svc = Get-Service -Name "ElishOtg" -ErrorAction SilentlyContinue }
if (-not $svc) {
    throw "elish-otg service not installed. Run install-all.ps1 first."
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
        byte[] lpInBuffer, uint nInBufferSize,
        byte[] lpOutBuffer, uint nOutBufferSize,
        out uint lpBytesReturned, IntPtr lpOverlapped);
}
"@
Add-Type -TypeDefinition $cs -ErrorAction SilentlyContinue | Out-Null

$h = [ElishOtgNative]::CreateFile("\\.\ElishOtg", [Convert]::ToUInt32("C0000000", 16), 3, [IntPtr]::Zero, 3, 0, [IntPtr]::Zero)
if ($h.IsInvalid) {
    throw "Failed to open \\.\ElishOtg, Win32 error: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
}

try {
    $IOCTL_STATUS_EX = [uint32]0x00222010
    $IOCTL_ON        = [uint32]0x00222004
    $IOCTL_OFF       = [uint32]0x00222008
    $IOCTL_AUTO      = [uint32]0x0022200C
    $out = New-Object byte[] 8
    $ret = [uint32]0

    if ($Action -eq "on") {
        if (-not [ElishOtgNative]::DeviceIoControl($h, $IOCTL_ON, $null, 0, $null, 0, [ref]$ret, [IntPtr]::Zero)) {
            $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
            if ($err -eq 170) { throw "External VBUS/charger detected (USBIN/VBUS=1). Refused 5V OTG to prevent backfeed." }
            throw "Failed to enable OTG, error: $err"
        }
        Write-Host "Manual OTG 5V ON (AutoMode disabled)" -ForegroundColor Green
    } elseif ($Action -eq "off") {
        if (-not [ElishOtgNative]::DeviceIoControl($h, $IOCTL_OFF, $null, 0, $null, 0, [ref]$ret, [IntPtr]::Zero)) {
            throw "Failed to disable OTG, error: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
        }
        Write-Host "Manual OTG 5V OFF (AutoMode disabled)" -ForegroundColor Yellow
    } elseif ($Action -eq "auto" -or $Action -eq "manual") {
        $inBuf = [byte[]]@($(if ($Action -eq "auto") { 1 } else { 0 }))
        if (-not [ElishOtgNative]::DeviceIoControl($h, $IOCTL_AUTO, $inBuf, 1, $null, 0, [ref]$ret, [IntPtr]::Zero)) {
            throw "Failed to set AutoMode, error: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
        }
        Write-Host ("AutoMode set to: {0}" -f $Action.ToUpper()) -ForegroundColor Cyan
    }

    if ([ElishOtgNative]::DeviceIoControl($h, $IOCTL_STATUS_EX, $null, 0, $out, 8, [ref]$ret, [IntPtr]::Zero)) {
        $otgOn   = ($out[0] -band 1) -ne 0
        $chgIn   = (($out[1] -band 0x10) -ne 0) -or ((-not $otgOn) -and (($out[2] -band 0x20) -ne 0))
        $dfp     = (($out[2] -band 0x01) -ne 0) -and ((($out[2] -band 0x40) -ne 0) -or (($out[3] -band 0x0C) -ne 0))
        $autoOn  = $out[5] -ne 0
        Write-Host ("Status -> AutoMode: {0} | 5V OTG: {1} | External VBUS: {2} | DFP(Host) Attached: {3} | TYPEC_MISC=0x{4:X2} TYPEC_SRC=0x{5:X2}" -f `
            ($(if($autoOn){"ON"}else{"OFF"})),
            ($(if($otgOn){"ON"}else{"OFF"})),
            ($(if($chgIn){"YES"}else{"NO"})),
            ($(if($dfp){"YES"}else{"NO"})),
            $out[2],
            $out[3])
    }
} finally {
    $h.Dispose()
}
