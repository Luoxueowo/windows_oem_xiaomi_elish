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
    Get-ChildItem $DrvDir -Directory | Sort-Object Name | Where-Object { $_.Name -notmatch "elish-gps$" -and $_.Name -notmatch "elish-torch$" -and $_.Name -notmatch "elish-rgpu$" } | ForEach-Object {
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

Write-Host "=== 5b. Registering 16_elish-gpu service (Adreno 650 bring-up) ===" -ForegroundColor Cyan
$gpuSys = Get-ChildItem $DrvDir -Filter "elish-gpu.sys" -Recurse | Select-Object -First 1 -ExpandProperty FullName
if ($gpuSys) {
    sc.exe stop elish-gpu 2>$null | Out-Null
    Start-Sleep -Milliseconds 500
    Copy-Item $gpuSys "C:\Windows\System32\drivers\elish-gpu.sys" -Force
    sc.exe create elish-gpu type= kernel start= demand binPath= "\SystemRoot\System32\drivers\elish-gpu.sys" 2>$null | Out-Null
    sc.exe config elish-gpu start= demand 2>$null | Out-Null
}

Write-Host "=== 5c. Installing 17_elish-rgpu (Adreno 650 WDDM 2.0 + Mesa Turnip/Zink) ===" -ForegroundColor Cyan
$rgpuDir = Join-Path $DrvDir "17_elish-rgpu"
if ((Test-Path $rgpuDir) -and (Test-Path (Join-Path $rgpuDir "elishrgpu.inf"))) {
    $fwSrc = Join-Path $rgpuDir "fw"
    if (Test-Path $fwSrc) {
        Get-ChildItem $fwSrc -File | ForEach-Object { Copy-Item $_.FullName "C:\Windows\System32\drivers\$($_.Name)" -Force }
    }
    $umdSrc = Join-Path $rgpuDir "umd"
    if (Test-Path $umdSrc) {
        Get-ChildItem $umdSrc -Filter "elishumd*.dll" | ForEach-Object {
            $dstUmd = "C:\Windows\System32\$($_.Name)"
            $needCopy = $true
            if (Test-Path $dstUmd) {
                $h1 = (Get-FileHash $_.FullName -Algorithm SHA256).Hash
                $h2 = (Get-FileHash $dstUmd -Algorithm SHA256).Hash
                if ($h1 -eq $h2) { $needCopy = $false }
            }
            if ($needCopy) {
                try {
                    Copy-Item $_.FullName $dstUmd -Force -ErrorAction Stop
                } catch {
                    $tmpUmd = "$dstUmd.new"
                    Copy-Item $_.FullName $tmpUmd -Force
                    Add-Type -TypeDefinition 'using System;using System.Runtime.InteropServices;public class ElishPendingMove{[DllImport("kernel32.dll",SetLastError=true,CharSet=CharSet.Unicode)]public static extern bool MoveFileEx(string src,string dst,int flags);}' -ErrorAction SilentlyContinue
                    [void][ElishPendingMove]::MoveFileEx($tmpUmd, $dstUmd, 5)
                    $script:RebootRequired = $true
                    $script:RebootDrivers.Add($_.Name)
                    Write-Host "  -> [将在重启后替换] $($_.Name) (当前被 DWM 占用)" -ForegroundColor Yellow
                }
            }
        }
    }
    function Copy-LockedSafe($srcDir, $dstDir) {
        New-Item -ItemType Directory -Path $dstDir -Force | Out-Null
        Get-ChildItem $srcDir -File | ForEach-Object {
            $dstFile = Join-Path $dstDir $_.Name
            $needCopy = $true
            if (Test-Path $dstFile) {
                $h1 = (Get-FileHash $_.FullName -Algorithm SHA256).Hash
                $h2 = (Get-FileHash $dstFile -Algorithm SHA256).Hash
                if ($h1 -eq $h2) { $needCopy = $false }
            }
            if ($needCopy) {
                try {
                    Copy-Item $_.FullName $dstFile -Force -ErrorAction Stop
                } catch {
                    $tmpFile = "$dstFile.new"
                    Copy-Item $_.FullName $tmpFile -Force
                    Add-Type -TypeDefinition 'using System;using System.Runtime.InteropServices;public class ElishPendingMove{[DllImport("kernel32.dll",SetLastError=true,CharSet=CharSet.Unicode)]public static extern bool MoveFileEx(string src,string dst,int flags);}' -ErrorAction SilentlyContinue
                    [void][ElishPendingMove]::MoveFileEx($tmpFile, $dstFile, 5)
                    $script:RebootRequired = $true
                    $script:RebootDrivers.Add($_.Name)
                }
            }
        }
    }
    $vkSrc = Join-Path $rgpuDir "vk"
    if (Test-Path $vkSrc) {
        Copy-LockedSafe $vkSrc "C:\elish\vk"
        if (-not (Test-Path "C:\Windows\System32\vulkan-1.dll")) {
            Copy-Item "$vkSrc\vulkan-1.dll" "C:\Windows\System32\vulkan-1.dll" -Force
        }
        if (-not (Test-Path "HKLM:\SOFTWARE\Khronos\Vulkan\Drivers")) { New-Item -Path "HKLM:\SOFTWARE\Khronos\Vulkan\Drivers" -Force | Out-Null }
        New-ItemProperty -Path "HKLM:\SOFTWARE\Khronos\Vulkan\Drivers" -Name "C:\elish\vk\elish_icd.json" -Value 0 -PropertyType DWord -Force | Out-Null
    }
    $vk64Src = Join-Path $rgpuDir "vk64"
    if (Test-Path $vk64Src) {
        Copy-LockedSafe $vk64Src "C:\elish\vk64"
        New-ItemProperty -Path "HKLM:\SOFTWARE\Khronos\Vulkan\Drivers" -Name "C:\elish\vk64\elish_icd_x64.json" -Value 0 -PropertyType DWord -Force | Out-Null
    }

    $rgpuDev = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.HardwareID -contains "ROOT\ELISHGPU" }
    if (-not $rgpuDev) {
        Add-Type -TypeDefinition 'using System;using System.Runtime.InteropServices;public class ElishGpuDev{[StructLayout(LayoutKind.Sequential)]public struct D{public uint s;public Guid g;public uint i;public IntPtr r;}[DllImport("setupapi.dll",SetLastError=true)]public static extern IntPtr SetupDiCreateDeviceInfoList(ref Guid g,IntPtr h);[DllImport("setupapi.dll",CharSet=CharSet.Unicode,SetLastError=true)]public static extern bool SetupDiCreateDeviceInfoW(IntPtr l,string n,ref Guid g,string d,IntPtr h,uint f,ref D o);[DllImport("setupapi.dll",CharSet=CharSet.Unicode,SetLastError=true)]public static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr l,ref D o,uint p,byte[] b,uint sz);[DllImport("setupapi.dll",SetLastError=true)]public static extern bool SetupDiCallClassInstaller(uint f,IntPtr l,ref D o);[DllImport("setupapi.dll")]public static extern bool SetupDiDestroyDeviceInfoList(IntPtr l);}' -ErrorAction SilentlyContinue
        $dg = [Guid]"{4d36e968-e325-11ce-bfc1-08002be10318}"
        $dh = [ElishGpuDev]::SetupDiCreateDeviceInfoList([ref]$dg, [IntPtr]::Zero)
        $dd = New-Object ElishGpuDev+D; $dd.s = [Runtime.InteropServices.Marshal]::SizeOf($dd)
        [void][ElishGpuDev]::SetupDiCreateDeviceInfoW($dh, "ELISHGPU", [ref]$dg, "Qualcomm Adreno 650 (elish)", [IntPtr]::Zero, 1, [ref]$dd)
        $db = [Text.Encoding]::Unicode.GetBytes("ROOT\ELISHGPU`0`0")
        [void][ElishGpuDev]::SetupDiSetDeviceRegistryPropertyW($dh, [ref]$dd, 1, $db, $db.Length)
        [void][ElishGpuDev]::SetupDiCallClassInstaller(0x19, $dh, [ref]$dd)
        [void][ElishGpuDev]::SetupDiDestroyDeviceInfoList($dh)
    }

    $rgpuInf = Join-Path $rgpuDir "elishrgpu.inf"
    $rgpuSys = Join-Path $rgpuDir "elishrgpu.sys"

    # 1) 打印待安装的驱动版本与哈希
    $newInfVer = "(未知)"
    if (Test-Path $rgpuInf) {
        $infRaw = Get-Content $rgpuInf -Raw -ErrorAction SilentlyContinue
        if ($infRaw -match '(?im)^\s*DriverVer\s*=\s*([^\r\n]+)') { $newInfVer = $Matches[1].Trim() }
    }
    $newHash = ""
    $newSysTime = ""
    $newFileVer = ""
    if (Test-Path $rgpuSys) {
        $newHash = (Get-FileHash $rgpuSys -Algorithm SHA256).Hash
        $fi = Get-Item $rgpuSys
        $newSysTime = $fi.LastWriteTime.ToString("yyyy-MM-dd HH:mm:ss")
        $newFileVer = $fi.VersionInfo.FileVersion
    }
    Write-Host ("  [待安装版本] DriverVer={0} | FileVer={1} | Time={2} | SHA256={3}" -f $newInfVer, $newFileVer, $newSysTime, ($newHash.Substring(0, [Math]::Min(12, $newHash.Length)))) -ForegroundColor Cyan

    # 2) 查询当前系统中正在运行的 elishrgpu 版本与路径
    $activeInf = $null
    $activeVer = "(未安装)"
    $rgpuPnp = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.HardwareID -contains "ROOT\ELISHGPU" } | Select-Object -First 1
    if ($rgpuPnp) {
        $pInf = Get-PnpDeviceProperty -InstanceId $rgpuPnp.InstanceId -KeyName "DEVPKEY_Device_DriverInfPath" -ErrorAction SilentlyContinue
        $pVer = Get-PnpDeviceProperty -InstanceId $rgpuPnp.InstanceId -KeyName "DEVPKEY_Device_DriverVersion" -ErrorAction SilentlyContinue
        if ($pInf -and $pInf.Data) { $activeInf = $pInf.Data.ToString().Trim() }
        if ($pVer -and $pVer.Data) { $activeVer = $pVer.Data.ToString().Trim() }
    }
    $activeSysPath = $null
    $activeHash = ""
    $svcImg = (Get-ItemProperty -Path "HKLM:\SYSTEM\CurrentControlSet\Services\elishrgpu" -Name "ImagePath" -ErrorAction SilentlyContinue).ImagePath
    if ($svcImg) {
        $resolved = $svcImg -replace '^\\SystemRoot\\', 'C:\Windows\'
        if (Test-Path $resolved) {
            $activeSysPath = $resolved
            $activeHash = (Get-FileHash $activeSysPath -Algorithm SHA256).Hash
        }
    }
    Write-Host ("  [当前运行中] InfName={0} | DriverVersion={1} | ImagePath={2} | SHA256={3}" -f $(if ($activeInf) { $activeInf } else { "(无)" }), $activeVer, $(if ($activeSysPath) { $activeSysPath } else { "(无)" }), $(if ($activeHash) { $activeHash.Substring(0, [Math]::Min(12, $activeHash.Length)) } else { "(无)" })) -ForegroundColor Cyan

    # 3) 枚举系统中已安装的所有 elishrgpu.inf 版本，先删除所有非当前使用中的旧版本
    $enumOut = & pnputil.exe /enum-drivers 2>$null
    $curPub = $null
    $curOrig = $null
    $curVer = $null
    $allOems = New-Object System.Collections.Generic.List[object]
    foreach ($line in $enumOut) {
        if ($line -match ':\s*(oem\d+\.inf)\s*$') {
            $curPub = $Matches[1]
            $curOrig = $null
            $curVer = $null
        } elseif ($curPub -and $line -match ':\s*(elishrgpu\.inf)\s*$') {
            $curOrig = $Matches[1]
        } elseif ($curPub -and $curOrig -and $line -match '(\d+/\d+/\d+\s+[0-9.]+)\s*$') {
            $curVer = $Matches[1]
        } elseif ($line -match '^\s*$') {
            if ($curPub -and $curOrig) {
                $allOems.Add([PSCustomObject]@{ Pub = $curPub; Orig = $curOrig; Ver = $curVer })
            }
            $curPub = $null; $curOrig = $null; $curVer = $null
        }
    }
    if ($curPub -and $curOrig) {
        $allOems.Add([PSCustomObject]@{ Pub = $curPub; Orig = $curOrig; Ver = $curVer })
    }

    Write-Host ("  [DriverStore 统计] 共发现 {0} 个 elishrgpu.inf 包：" -f $allOems.Count) -ForegroundColor Cyan
    foreach ($entry in $allOems) {
        $isActive = ($activeInf -and ($entry.Pub -ieq $activeInf))
        $tag = if ($isActive) { "运行中-保留" } else { "未使用-将删除" }
        Write-Host ("    - {0} | 版本={1} [{2}]" -f $entry.Pub, $(if ($entry.Ver) { $entry.Ver } else { "未知" }), $tag) -ForegroundColor DarkGray
        if (-not $isActive) {
            $delOut = & pnputil.exe /delete-driver $entry.Pub /force 2>&1
            if ($LASTEXITCODE -eq 0) {
                Write-Host ("      -> [已删除] {0}" -f $entry.Pub) -ForegroundColor Green
            } else {
                Write-Host ("      -> [删除失败 exit={0}] {1}: {2}" -f $LASTEXITCODE, $entry.Pub, ($delOut -join " ")) -ForegroundColor Yellow
            }
        }
    }

    # 4) 若已有运行中的 elishrgpu 则仅暂存新包（避免触发在线 StopDevice 导致 0x101 蓝屏）；首次全新安装时允许按 $StageOnly 绑定
    if (Test-Path $rgpuInf) {
        $rgpuStageOnly = if ($activeInf) { $true } else { [bool]$StageOnly }
        Install-InfPackage -InfPath $rgpuInf -StageOnlyMode:$rgpuStageOnly
    }

    # 5) 清理误放的 System32\drivers\elishrgpu.sys；DriverStore 由 TrustedInstaller 保护，直接把服务 ImagePath 指向新暂存的 DriverStore 目录
    Remove-Item "C:\Windows\System32\drivers\elishrgpu.sys" -Force -ErrorAction SilentlyContinue
    if (Test-Path $rgpuSys) {
        $stagedSys = $null
        Get-ChildItem "C:\Windows\System32\DriverStore\FileRepository" -Directory -Filter "elishrgpu.inf_*" -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTime -Descending | ForEach-Object {
                if (-not $stagedSys) {
                    $cand = Join-Path $_.FullName "elishrgpu.sys"
                    if (Test-Path $cand) {
                        $candHash = (Get-FileHash $cand -Algorithm SHA256).Hash
                        if ($candHash -eq $newHash) { $stagedSys = $cand }
                    }
                }
            }
        if ($stagedSys) {
            $newImagePath = $stagedSys -replace '^C:\\Windows\\', '\SystemRoot\'
            $rgpuSvcKey = "HKLM:\SYSTEM\CurrentControlSet\Services\elishrgpu"
            if (-not (Test-Path $rgpuSvcKey)) {
                $script:RebootRequired = $true
                $script:RebootDrivers.Add("elishrgpu.sys")
                Write-Host "  -> [首次暂存] elishrgpu 服务尚未绑定，重启后将自动加载新驱动" -ForegroundColor Yellow
            } elseif ($activeHash -ne $newHash -or $svcImg -ine $newImagePath) {
                Set-ItemProperty -Path $rgpuSvcKey -Name "ImagePath" -Value $newImagePath -Type ExpandString -ErrorAction SilentlyContinue
                $script:RebootRequired = $true
                $script:RebootDrivers.Add("elishrgpu.sys")
                Write-Host ("  -> [已切换 ImagePath，重启后加载新驱动] {0} (旧={1} -> 新={2})" -f $newImagePath, $(if ($activeHash) { $activeHash.Substring(0,12) } else { "无" }), $newHash.Substring(0,12)) -ForegroundColor Yellow
            } else {
                Write-Host ("  -> [OK] 当前服务 ImagePath 已指向最新版本 ({0})" -f $newHash.Substring(0,12)) -ForegroundColor Green
            }
        } else {
            Write-Warning ("  -> [WARN] 未在 DriverStore 中找到 SHA256={0} 的新 elishrgpu.sys" -f $newHash.Substring(0,12))
        }
    }

    $rgpuParams = "HKLM:\SYSTEM\CurrentControlSet\Services\elishrgpu\Parameters"
    if (-not (Test-Path $rgpuParams)) { New-Item -Path $rgpuParams -Force | Out-Null }
    New-ItemProperty -Path $rgpuParams -Name "UmdAllow" -Value "dwm.exe;dxgiadaptercache.exe;SystemSettings.exe;Taskmgr.exe" -PropertyType String -Force | Out-Null
    if (-not (Get-ItemProperty -Path $rgpuParams -Name "DisplayEnable" -ErrorAction SilentlyContinue)) {
        New-ItemProperty -Path $rgpuParams -Name "DisplayEnable" -Value 0 -PropertyType DWord -Force | Out-Null
    }
    Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\0*" -ErrorAction SilentlyContinue |
        Where-Object { $_.DriverDesc -eq "Qualcomm Adreno 650 (elish)" } | ForEach-Object {
            $umd4 = @("elishumd.dll", "elishumd.dll", "elishumd.dll", "elishumd.dll")
            Set-ItemProperty -Path $_.PSPath -Name "UserModeDriverName" -Value $umd4 -Type MultiString -ErrorAction SilentlyContinue
            Set-ItemProperty -Path $_.PSPath -Name "UserModeDriverNameWow" -Value $umd4 -Type MultiString -ErrorAction SilentlyContinue
        }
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
