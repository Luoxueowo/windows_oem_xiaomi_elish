param(
    [ValidateSet("status", "auth", "display-on", "display-off", "debug-on", "debug-off")]
    [string]$Action = "status"
)

$ErrorActionPreference = "Stop"

$rgpuParams = "HKLM:\SYSTEM\CurrentControlSet\Services\elishrgpu\Parameters"
function Get-BasicDisplayDevs {
    Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Where-Object {
        ($_.HardwareID -notcontains "ROOT\ELISHGPU") -and
        ($_.InstanceId -notlike "ROOT\ELISHGPU*") -and
        ($_.InstanceId -notlike "SWD\REMOTEDISPLAYENUM*")
    }
}
if ($Action -eq "display-on" -or $Action -eq "display-off") {
    $val = if ($Action -eq "display-on") { 1 } else { 0 }
    if (-not (Test-Path $rgpuParams)) { New-Item -Path $rgpuParams -Force | Out-Null }
    New-ItemProperty -Path $rgpuParams -Name "DisplayEnable" -Value $val -PropertyType DWord -Force | Out-Null
    $basicDevs = @(Get-BasicDisplayDevs)
    if ($basicDevs.Count -gt 0) {
        $cfg = if ($Action -eq "display-on") { 1 } else { 0 }
        foreach ($bd in $basicDevs) {
            $bdKey = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($bd.InstanceId)"
            if (Test-Path $bdKey) {
                Set-ItemProperty -Path $bdKey -Name "ConfigFlags" -Value $cfg -Type DWord
                $gpu0State = if ($cfg -eq 1) { "disabled (ConfigFlags=1)" } else { "enabled (ConfigFlags=0)" }
                Write-Host ("{0} ({1}) -> {2} for next boot." -f $bd.FriendlyName, $bd.InstanceId, $gpu0State) -ForegroundColor Cyan
            }
        }
    } else {
        Write-Warning "No non-elishrgpu Display device found to toggle ConfigFlags."
    }
    Write-Host "elishrgpu DisplayEnable set to $val. Cold-shutdown & boot tablet to apply." -ForegroundColor Cyan
    return
}
if ($Action -eq "debug-on" -or $Action -eq "debug-off") {
    $val = if ($Action -eq "debug-on") { 1 } else { 0 }
    if (-not (Test-Path $rgpuParams)) { New-Item -Path $rgpuParams -Force | Out-Null }
    New-ItemProperty -Path $rgpuParams -Name "DebugLog" -Value $val -PropertyType DWord -Force | Out-Null
    Write-Host "elishrgpu DebugLog set to $val." -ForegroundColor Cyan
    return
}

# Show WDDM 2.0 (17_elish-rgpu) status
$rgpuDev = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.HardwareID -contains "ROOT\ELISHGPU" }
$dispVal = (Get-ItemProperty -Path $rgpuParams -Name "DisplayEnable" -ErrorAction SilentlyContinue).DisplayEnable
$umdVal  = (Get-ItemProperty -Path $rgpuParams -Name "UmdAllow" -ErrorAction SilentlyContinue).UmdAllow
$vkArm   = Test-Path "C:\elish\vk\vulkan_freedreno.dll"
$vkX64   = Test-Path "C:\elish\vk64\vulkan_freedreno.dll"
$umdDll  = Test-Path "C:\Windows\System32\elishumd.dll"
if ($rgpuDev) {
    Write-Host ("WDDM Device: {0} | Status={1} | DisplayEnable={2} | UMD={3} | VK(ARM64/x64)={4}/{5}" -f $rgpuDev.FriendlyName, $rgpuDev.Status, ($dispVal -as [int]), $umdDll, $vkArm, $vkX64) -ForegroundColor Green
    if ($umdVal) { Write-Host "UmdAllow: $umdVal" }
    $buOk    = (Get-ItemProperty -Path $rgpuParams -Name "BringUpOk" -ErrorAction SilentlyContinue).BringUpOk
    $buStage = (Get-ItemProperty -Path $rgpuParams -Name "BringUpStage" -ErrorAction SilentlyContinue).BringUpStage
    $buCode  = (Get-ItemProperty -Path $rgpuParams -Name "BringUpCode" -ErrorAction SilentlyContinue).BringUpCode
    if ($null -ne $buOk) {
        Write-Host ("BringUp: Ok={0} Stage={1} Code=0x{2:X8}" -f $buOk, $buStage, ($buCode -as [uint32])) -ForegroundColor Cyan
    }
    $bdFirst = Get-BasicDisplayDevs | Select-Object -First 1
    $gpu0Key = if ($bdFirst) { "HKLM:\SYSTEM\CurrentControlSet\Enum\$($bdFirst.InstanceId)" } else { $null }
    $gpu0Cfg = if ($gpu0Key -and (Test-Path $gpu0Key)) { (Get-ItemProperty -Path $gpu0Key -Name "ConfigFlags" -ErrorAction SilentlyContinue).ConfigFlags } else { $null }
    $svcImg = (Get-ItemProperty -Path "HKLM:\SYSTEM\CurrentControlSet\Services\elishrgpu" -Name "ImagePath" -ErrorAction SilentlyContinue).ImagePath
    $imgSha = ""
    if ($svcImg) {
        $resolved = $svcImg -replace '^\\SystemRoot\\', 'C:\Windows\'
        if (Test-Path $resolved) { $imgSha = (Get-FileHash $resolved -Algorithm SHA256).Hash.Substring(0, 12) }
    }
    Write-Host ("GPU0(BasicDisplay) ConfigFlags={0} | elishrgpu.sys SHA256={1}" -f $(if ($null -ne $gpu0Cfg) { $gpu0Cfg } else { "N/A" }), $(if ($imgSha) { $imgSha } else { "N/A" }))
} else {
    Write-Host "WDDM Device: ROOT\ELISHGPU not present yet" -ForegroundColor Yellow
}

if ($Action -eq "auth" -or (Get-Service -Name "elish-gpu" -ErrorAction SilentlyContinue)) {
    $svc = Get-Service -Name "elish-gpu" -ErrorAction SilentlyContinue
    if (-not $svc) {
        if ($Action -eq "auth") { throw "elish-gpu service not installed. Run install-all.ps1 first." }
        return
    }
    if ($svc.Status -ne "Running") {
        Start-Service -Name $svc.Name
    }

    $cs = @"
using System;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

public static class ElishGpuNative {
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

    $h = [ElishGpuNative]::CreateFile("\\.\ElishGpu", [Convert]::ToUInt32("C0000000", 16), 3, [IntPtr]::Zero, 3, 0, [IntPtr]::Zero)
    if ($h.IsInvalid) {
        throw "Failed to open \\.\ElishGpu, Win32 error: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
    }

    try {
        $IOCTL_GET_STATUS = [uint32]0x00226000
        $IOCTL_AUTH_ZAP   = [uint32]0x0022A004
        $ret = [uint32]0

        if ($Action -eq "auth") {
            $authOut = New-Object byte[] 20
            if (-not [ElishGpuNative]::DeviceIoControl($h, $IOCTL_AUTH_ZAP, $null, 0, $authOut, 20, [ref]$ret, [IntPtr]::Zero)) {
                throw "IOCTL_ELISHGPU_AUTH_ZAP failed, error: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
            }
            $aSt = [BitConverter]::ToUInt32($authOut, 4)
            $aRs = [BitConverter]::ToUInt32($authOut, 8)
            $rSt = [BitConverter]::ToUInt32($authOut, 12)
            $rRs = [BitConverter]::ToUInt32($authOut, 16)
            Write-Host ("ZapAuthStatus=0x{0:X8} Res=0x{1:X8} | RemoteStateStatus=0x{2:X8} Res=0x{3:X8}" -f $aSt, $aRs, $rSt, $rRs) -ForegroundColor Cyan
        }

        $stOut = New-Object byte[] 104
        if ([ElishGpuNative]::DeviceIoControl($h, $IOCTL_GET_STATUS, $null, 0, $stOut, 104, [ref]$ret, [IntPtr]::Zero)) {
            $cxBefore = [BitConverter]::ToUInt32($stOut, 8)
            $cxAfter  = [BitConverter]::ToUInt32($stOut, 12)
            $gmuCbcr  = [BitConverter]::ToUInt32($stOut, 24)
            $smmuScr0 = [BitConverter]::ToUInt32($stOut, 28)
            $smmuIdr0 = [BitConverter]::ToUInt32($stOut, 32)
            $gxGdscr  = [BitConverter]::ToUInt32($stOut, 44)
            $falIntf  = [BitConverter]::ToUInt32($stOut, 52)
            $gmuGen7  = [BitConverter]::ToUInt32($stOut, 60)
            $zapMdt   = [BitConverter]::ToUInt32($stOut, 68)
            $zapSz    = [BitConverter]::ToUInt32($stOut, 72)
            $zapAuth  = [BitConverter]::ToUInt32($stOut, 88)
            Write-Host ("CX_GDSCR: 0x{0:X8} -> 0x{1:X8} | GMU_CBCR: 0x{2:X8} | GX_GDSCR: 0x{3:X8}" -f $cxBefore, $cxAfter, $gmuCbcr, $gxGdscr)
            Write-Host ("SMMU sCR0=0x{0:X8} IDR0=0x{1:X8} | FAL_INTF=0x{2:X8} GMU_GEN7=0x{3:X8}" -f $smmuScr0, $smmuIdr0, $falIntf, $gmuGen7)
            Write-Host ("a650_zap.mdt st=0x{0:X8} size={1} | ZapAuthStatus=0x{2:X8}" -f $zapMdt, $zapSz, $zapAuth)
        }
    } finally {
        $h.Dispose()
    }
}
