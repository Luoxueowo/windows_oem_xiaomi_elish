param(
    [string]$RootPath = (Split-Path -Parent $PSScriptRoot),
    [switch]$StageOnly,
    [switch]$NoRebootPrompt,
    [int]$AutoRebootSeconds = 0,
    [switch]$LiveInstall,
    [switch]$SkipKona
)

$ErrorActionPreference = "Continue"
$KonaDir = Join-Path $RootPath "Platform\Kona"
$DrvDir  = Join-Path $RootPath "Platform\Drivers"
$FwDir   = Join-Path $RootPath "Platform\Extensions\Firmware\System32_drivers"
$ScrDir  = Join-Path $RootPath "Platform\Extensions\Scripts"

$script:RebootRequired = $false
$script:RebootDrivers  = New-Object System.Collections.Generic.List[string]

function Install-InfPackage {
    param(
        [string]$InfPath,
        [switch]$StageOnlyMode
    )
    $relName = Split-Path $InfPath -Leaf
    Write-Host "Installing $InfPath"
    if ($StageOnlyMode -or (-not $LiveInstall)) {
        & pnputil.exe /add-driver "$InfPath" | Out-Host
        $code = $LASTEXITCODE
        if ($code -eq 0 -or $code -eq 3010 -or $code -eq 1641) {
            $script:RebootRequired = $true
            $script:RebootDrivers.Add($relName)
        }
    } else {
        & pnputil.exe /add-driver "$InfPath" /install | Out-Host
        $code = $LASTEXITCODE
    }
    # Guard against Windows PnP auto-scheduling an unexpected mid-script reboot timer
    & shutdown.exe /a 2>$null | Out-Null

    if ($code -eq 3010 -or $code -eq 1641) {
        $script:RebootRequired = $true
        $script:RebootDrivers.Add($relName)
        Write-Host "  -> [需重启生效] $relName (exit=$code，已推迟至全部安装完成后统一重启)" -ForegroundColor Yellow
    } elseif ($code -eq 0) {
        Write-Host "  -> [OK] $relName" -ForegroundColor Green
    } elseif ($code -eq 259) {
        Write-Host "  -> [已安装/无匹配变更] $relName" -ForegroundColor DarkGray
    } else {
        Write-Warning "  -> [WARN] $relName 返回状态码 $code（已继续安装后续驱动）"
    }
}

Write-Host "=== 0. Ensuring BCD boot settings (via ESP /store) & importing ElishTestDriverCert.cer ===" -ForegroundColor Cyan
$espMountedHere = $false
if (-not (Test-Path "S:\EFI\Microsoft\Boot\BCD")) {
    & mountvol.exe S: /S 2>$null | Out-Null
    if (Test-Path "S:\EFI\Microsoft\Boot\BCD") { $espMountedHere = $true }
}
if (Test-Path "S:\EFI\Microsoft\Boot\BCD") {
    $bcdStore = "S:\EFI\Microsoft\Boot\BCD"
    & bcdedit.exe /store $bcdStore /set "{bootmgr}" displayorder "{default}" 2>$null | Out-Null
    & bcdedit.exe /store $bcdStore /set "{bootmgr}" displaybootmenu no 2>$null | Out-Null
    & bcdedit.exe /store $bcdStore /timeout 0 2>$null | Out-Null
    & bcdedit.exe /store $bcdStore /set "{default}" testsigning on 2>$null | Out-Null
    & bcdedit.exe /store $bcdStore /set "{default}" nointegritychecks on 2>$null | Out-Null
    & bcdedit.exe /store $bcdStore /set "{default}" bootstatuspolicy ignoreallfailures 2>$null | Out-Null
    & bcdedit.exe /store $bcdStore /set "{default}" recoveryenabled no 2>$null | Out-Null
    if ($espMountedHere) { & mountvol.exe S: /D 2>$null | Out-Null }
}
$cerPath = Join-Path $DrvDir "ElishTestDriverCert.cer"
if (Test-Path $cerPath) {
    $cerObj = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($cerPath)
    $now = Get-Date
    if ($now -lt $cerObj.NotBefore) {
        $targetDate = $cerObj.NotBefore.ToLocalTime().AddDays(1)
        Set-Date -Date $targetDate | Out-Null
        Write-Host "Tablet RTC ($($now.ToString('yyyy-MM-dd'))) < Cert NotBefore ($($cerObj.NotBefore.ToString('yyyy-MM-dd'))), synced clock -> $($targetDate.ToString('yyyy-MM-dd'))" -ForegroundColor Yellow
    }
    certutil -addstore -f Root $cerPath | Out-Null
    certutil -addstore -f TrustedPublisher $cerPath | Out-Null
    Write-Host "Imported certificate -> LocalMachine\Root & TrustedPublisher ($($cerObj.Thumbprint))" -ForegroundColor Green
}

Write-Host "=== 1. Copying firmware tree to C:\Windows\System32\drivers ===" -ForegroundColor Cyan
if (Test-Path $FwDir) {
    Get-ChildItem $FwDir -Directory | ForEach-Object {
        $dstSub = Join-Path "C:\Windows\System32\drivers" $_.Name
        New-Item -ItemType Directory -Path $dstSub -Force | Out-Null
        Copy-Item (Join-Path $_.FullName "*") $dstSub -Recurse -Force
        Write-Host "Copied directory -> $dstSub"
    }
    Get-ChildItem $FwDir -File | Where-Object { $_.Name -ne "README.md" } | ForEach-Object {
        Copy-Item $_.FullName "C:\Windows\System32\drivers\" -Force
        Write-Host "Copied file -> $($_.Name)"
    }
}

Write-Host "=== 2. Installing Kona platform drivers (01..16 in priority order) ===" -ForegroundColor Cyan
if (-not $SkipKona -and (Test-Path $KonaDir)) {
    Get-ChildItem $KonaDir -Directory | Sort-Object Name | ForEach-Object {
        Get-ChildItem $_.FullName -Filter "*.inf" -Recurse | Sort-Object FullName | ForEach-Object {
            Install-InfPackage -InfPath $_.FullName -StageOnlyMode:$StageOnly
        }
    }
}

Write-Host "=== 3. Installing Xiaomi Pad 5 Pro drivers (01..14 in priority order, excluding GPS/Torch before node creation) ===" -ForegroundColor Cyan
if (Test-Path $DrvDir) {
    Get-ChildItem $DrvDir -Directory | Sort-Object Name | Where-Object { $_.Name -notmatch "elish-gps$" -and $_.Name -notmatch "elish-torch$" } | ForEach-Object {
        $dirName = $_.Name
        Get-ChildItem $_.FullName -Filter "*.inf" -Recurse | Sort-Object FullName | ForEach-Object {
            Install-InfPackage -InfPath $_.FullName -StageOnlyMode:$StageOnly
        }
    }
}

Write-Host "=== 4. Creating ROOT\ELISH_GPS node (if missing) & installing 10_elish-gps ===" -ForegroundColor Cyan
$gpsDev = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.HardwareID -like "*ELISH_GPS*" }
if (-not $gpsDev) {
    Add-Type -TypeDefinition 'using System;using System.Runtime.InteropServices;public class GpsDev{[StructLayout(LayoutKind.Sequential)]public struct D{public uint s;public Guid g;public uint i;public IntPtr r;}[DllImport("setupapi.dll",SetLastError=true)]public static extern IntPtr SetupDiCreateDeviceInfoList(ref Guid g,IntPtr h);[DllImport("setupapi.dll",CharSet=CharSet.Unicode,SetLastError=true)]public static extern bool SetupDiCreateDeviceInfoW(IntPtr l,string n,ref Guid g,string d,IntPtr h,uint f,ref D o);[DllImport("setupapi.dll",CharSet=CharSet.Unicode,SetLastError=true)]public static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr l,ref D o,uint p,byte[] b,uint sz);[DllImport("setupapi.dll",SetLastError=true)]public static extern bool SetupDiCallClassInstaller(uint f,IntPtr l,ref D o);[DllImport("setupapi.dll")]public static extern bool SetupDiDestroyDeviceInfoList(IntPtr l);}'
    $g = [Guid]"{4d36e978-e325-11ce-bfc1-08002be10318}"
    $h = [GpsDev]::SetupDiCreateDeviceInfoList([ref]$g, [IntPtr]::Zero)
    $d = New-Object GpsDev+D; $d.s = [Runtime.InteropServices.Marshal]::SizeOf($d)
    [void][GpsDev]::SetupDiCreateDeviceInfoW($h, "ELISH_GPS", [ref]$g, "Xiaomi Pad 5 Pro Airoha AG3335 GNSS (COM)", [IntPtr]::Zero, 1, [ref]$d)
    $b = [Text.Encoding]::Unicode.GetBytes("ROOT\ELISH_GPS`0`0")
    [void][GpsDev]::SetupDiSetDeviceRegistryPropertyW($h, [ref]$d, 1, $b, $b.Length)
    [void][GpsDev]::SetupDiCallClassInstaller(0x19, $h, [ref]$d)
    [void][GpsDev]::SetupDiDestroyDeviceInfoList($h)
}
$gpsInf = Get-ChildItem $DrvDir -Filter "elish-gps.inf" -Recurse | Select-Object -First 1 -ExpandProperty FullName
if ($gpsInf) {
    Install-InfPackage -InfPath $gpsInf -StageOnlyMode:$StageOnly
}

Write-Host "=== 5. Registering 11_elish-otg service (Auto OTG) ===" -ForegroundColor Cyan
$otgSys = Get-ChildItem $DrvDir -Filter "elish-otg.sys" -Recurse | Select-Object -First 1 -ExpandProperty FullName
if ($otgSys) {
    sc.exe stop elish-otg 2>$null | Out-Null
    Start-Sleep -Milliseconds 500
    Copy-Item $otgSys "C:\Windows\System32\drivers\elish-otg.sys" -Force
    sc.exe create elish-otg type= kernel start= auto binPath= "\SystemRoot\System32\drivers\elish-otg.sys" 2>$null | Out-Null
    sc.exe config elish-otg start= auto 2>$null | Out-Null
    sc.exe start elish-otg 2>$null | Out-Null
}

Write-Host "=== 5a. Registering 15_elish-rtc service (PM8150 Time Sync) ===" -ForegroundColor Cyan
$rtcSys = Get-ChildItem $DrvDir -Filter "elish-rtc.sys" -Recurse | Select-Object -First 1 -ExpandProperty FullName
if ($rtcSys) {
    sc.exe stop elish-rtc 2>$null | Out-Null
    Start-Sleep -Milliseconds 500
    Copy-Item $rtcSys "C:\Windows\System32\drivers\elish-rtc.sys" -Force
    sc.exe create elish-rtc type= kernel start= system binPath= "\SystemRoot\System32\drivers\elish-rtc.sys" 2>$null | Out-Null
    sc.exe config elish-rtc start= system 2>$null | Out-Null
    sc.exe start elish-rtc 2>$null | Out-Null
}

Write-Host "=== 5b. Creating ROOT\ELISH_TORCH node (if missing) & installing 12_elish-torch ===" -ForegroundColor Cyan
$torchDev = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.HardwareID -like "*ELISH_TORCH*" }
if (-not $torchDev) {
    Add-Type -TypeDefinition 'using System;using System.Runtime.InteropServices;public class TorchDev{[StructLayout(LayoutKind.Sequential)]public struct D{public uint s;public Guid g;public uint i;public IntPtr r;}[DllImport("setupapi.dll",SetLastError=true)]public static extern IntPtr SetupDiCreateDeviceInfoList(ref Guid g,IntPtr h);[DllImport("setupapi.dll",CharSet=CharSet.Unicode,SetLastError=true)]public static extern bool SetupDiCreateDeviceInfoW(IntPtr l,string n,ref Guid g,string d,IntPtr h,uint f,ref D o);[DllImport("setupapi.dll",CharSet=CharSet.Unicode,SetLastError=true)]public static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr l,ref D o,uint p,byte[] b,uint sz);[DllImport("setupapi.dll",SetLastError=true)]public static extern bool SetupDiCallClassInstaller(uint f,IntPtr l,ref D o);[DllImport("setupapi.dll")]public static extern bool SetupDiDestroyDeviceInfoList(IntPtr l);}'
    $tg = [Guid]"{4d36e97d-e325-11ce-bfc1-08002be10318}"
    $th = [TorchDev]::SetupDiCreateDeviceInfoList([ref]$tg, [IntPtr]::Zero)
    $td = New-Object TorchDev+D; $td.s = [Runtime.InteropServices.Marshal]::SizeOf($td)
    [void][TorchDev]::SetupDiCreateDeviceInfoW($th, "ELISH_TORCH", [ref]$tg, "Xiaomi Pad 5 Pro PM8150L Torch LED", [IntPtr]::Zero, 1, [ref]$td)
    $tb = [Text.Encoding]::Unicode.GetBytes("ROOT\ELISH_TORCH`0`0")
    [void][TorchDev]::SetupDiSetDeviceRegistryPropertyW($th, [ref]$td, 1, $tb, $tb.Length)
    [void][TorchDev]::SetupDiCallClassInstaller(0x19, $th, [ref]$td)
    [void][TorchDev]::SetupDiDestroyDeviceInfoList($th)
}
$torchInf = Get-ChildItem $DrvDir -Filter "elish-torch.inf" -Recurse | Select-Object -First 1 -ExpandProperty FullName
if ($torchInf) {
    Install-InfPackage -InfPath $torchInf -StageOnlyMode:$StageOnly
}

Write-Host "`n============================================================" -ForegroundColor Cyan
if ($script:RebootRequired) {
    Write-Host "全部驱动已安装完成！以下驱动需要重启平板后生效：" -ForegroundColor Yellow
    $script:RebootDrivers | Select-Object -Unique | ForEach-Object { Write-Host "  - $_" -ForegroundColor Yellow }
} else {
    Write-Host "全部驱动已安装完成！建议重启一次平板以确保全部服务按 Boot 顺序加载。" -ForegroundColor Green
}

if ($AutoRebootSeconds -gt 0) {
    Write-Host "`n将在 $AutoRebootSeconds 秒后自动重启平板，按任意键或 Ctrl+C 可取消自动重启..." -ForegroundColor Cyan
    $cancelled = $false
    for ($sec = $AutoRebootSeconds; $sec -gt 0; $sec--) {
        Write-Host "`r剩余 $sec 秒自动重启...   " -NoNewline -ForegroundColor Yellow
        for ($tick = 0; $tick -lt 10; $tick++) {
            if ([Console]::KeyAvailable) {
                $null = [Console]::ReadKey($true)
                $cancelled = $true
                break
            }
            Start-Sleep -Milliseconds 100
        }
        if ($cancelled) { break }
    }
    Write-Host ""
    if ($cancelled) {
        Write-Host "已取消自动重启，请稍后手动重启平板。" -ForegroundColor Green
    } else {
        Write-Host "正在重启平板..." -ForegroundColor Yellow
        Restart-Computer -Force
    }
} elseif ($script:RebootRequired -and -not $NoRebootPrompt) {
    $ans = Read-Host "`n是否立即重启平板？输入 Y 立即重启，直接回车稍后手动重启"
    if ($ans -match '^[Yy]$') {
        Restart-Computer -Force
    }
}
