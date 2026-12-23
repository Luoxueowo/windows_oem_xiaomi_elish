param(
    [string]$RootPath = (Split-Path -Parent $PSScriptRoot),
    [switch]$StageOnly,
    [switch]$NoRebootPrompt,
    [int]$AutoRebootSeconds = 0,
    [switch]$LiveInstall,
    [switch]$SkipKona,
    [switch]$OnlyD3D11Umd
)


# Always relaunch this installer with a high-integrity token before touching
# DriverStore, System32, BCD, certificates or HKLM. An account named
# "Administrator" is not necessarily running an elevated PowerShell token.
function ConvertTo-PsSingleQuotedLiteral {
    param([Parameter(Mandatory = $true)][string]$Value)
    return "'" + $Value.Replace("'", "''") + "'"
}

function Test-ElishProcessElevated {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

if (-not (Test-ElishProcessElevated)) {
    if ($env:ELISH_INSTALL_ELEVATION_RELAUNCHED -eq '1') {
        throw 'The elevated child process still does not have an Administrator token. Check UAC policy and launch Windows PowerShell as Administrator.'
    }
    $scriptFull = [IO.Path]::GetFullPath($PSCommandPath)
    $rootFull = [IO.Path]::GetFullPath($RootPath)
    $workingFull = [IO.Path]::GetFullPath((Get-Location).Path)

    $invoke = '& ' + (ConvertTo-PsSingleQuotedLiteral $scriptFull) + ' -RootPath ' + (ConvertTo-PsSingleQuotedLiteral $rootFull)
    if ($StageOnly) { $invoke += ' -StageOnly' }
    if ($NoRebootPrompt) { $invoke += ' -NoRebootPrompt' }
    if ($AutoRebootSeconds -ne 0) { $invoke += ' -AutoRebootSeconds ' + $AutoRebootSeconds }
    if ($LiveInstall) { $invoke += ' -LiveInstall' }
    if ($SkipKona) { $invoke += ' -SkipKona' }
    if ($OnlyD3D11Umd) { $invoke += ' -OnlyD3D11Umd' }

    $childScript = @"
`$ErrorActionPreference = 'Stop'
`$env:ELISH_INSTALL_ELEVATION_RELAUNCHED = '1'
Set-Location -LiteralPath $(ConvertTo-PsSingleQuotedLiteral $workingFull)
try {
    $invoke
    exit 0
}
catch {
    Write-Host ('ELISH INSTALL FAILED: ' + `$_.Exception.Message) -ForegroundColor Red
    exit 1
}
"@
    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($childScript))
    $windowsPowerShell = Join-Path $env:WINDIR 'System32\WindowsPowerShell\v1.0\powershell.exe'
    if (-not (Test-Path -LiteralPath $windowsPowerShell -PathType Leaf)) {
        throw "Windows PowerShell 5.1 executable was not found: $windowsPowerShell"
    }

    Write-Host '当前 PowerShell 不是提升权限的管理员进程，正在请求 UAC 提权。' -ForegroundColor Yellow
    Write-Host '请在 UAC 对话框中选择“是”；安装操作将在提升权限的新窗口中继续。' -ForegroundColor Yellow
    try {
        $elevatedProcess = Start-Process -FilePath $windowsPowerShell `
            -ArgumentList "-NoProfile -ExecutionPolicy Bypass -EncodedCommand $encoded" `
            -Verb RunAs -WorkingDirectory $workingFull -Wait -PassThru -ErrorAction Stop
    }
    catch {
        throw "无法获得管理员提升权限（可能取消了 UAC）：$($_.Exception.Message)"
    }
    if ($elevatedProcess.ExitCode -ne 0) {
        throw "提升权限的安装进程返回失败代码 $($elevatedProcess.ExitCode)。请查看新窗口中的具体错误。"
    }
    return
}

$ErrorActionPreference = "Continue"

$KonaDir = Join-Path $RootPath "Platform\Kona"
$DrvDir  = Join-Path $RootPath "Platform\Drivers"
$FwDir   = Join-Path $RootPath "Platform\Extensions\Firmware\System32_drivers"
$ScrDir  = Join-Path $RootPath "Platform\Extensions\Scripts"

$script:RebootRequired = $false
$script:RebootDrivers  = New-Object System.Collections.Generic.List[string]

function Install-AtomicD3D11UmdFile {
    param(
        [Parameter(Mandatory = $true)][string]$SourcePath,
        [Parameter(Mandatory = $true)][string]$DestinationPath
    )

    if (-not (Test-Path -LiteralPath $SourcePath -PathType Leaf)) {
        throw "Native ARM64 DXVK UMD source is missing: $SourcePath"
    }
    if ((Get-Item -LiteralPath $SourcePath).Length -le 0) {
        throw "Native ARM64 DXVK UMD source is empty: $SourcePath"
    }
    $sourceHash = (Get-FileHash -LiteralPath $SourcePath -Algorithm SHA256).Hash
    $destinationDirectory = Split-Path -Parent $DestinationPath
    New-Item -ItemType Directory -Path $destinationDirectory -Force | Out-Null

    if (Test-Path -LiteralPath $DestinationPath -PathType Leaf) {
        $currentHash = (Get-FileHash -LiteralPath $DestinationPath -Algorithm SHA256).Hash
        if ($currentHash -eq $sourceHash) {
            Write-Host "  -> [无需替换] elish_d3d11umd.dll 已是目标版本 (SHA256=$($sourceHash.Substring(0,12)))" -ForegroundColor Green
            return [pscustomobject]@{ RebootRequired = $false; AlreadyCurrent = $true; BackupPath = $null; Hash = $sourceHash }
        }
    }

    if (-not ('ElishAtomicUmdNative' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class ElishAtomicUmdNative {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool MoveFileEx(string existingFileName, string newFileName, uint flags);
}
'@ -ErrorAction Stop
    }

    $leaf = [IO.Path]::GetFileName($DestinationPath)
    $token = [Guid]::NewGuid().ToString('N')
    $stagedPath = Join-Path $destinationDirectory ('.' + $leaf + '.stage.' + $token)
    $backupPath = Join-Path $destinationDirectory ('.' + $leaf + '.backup.' + (Get-Date -Format 'yyyyMMdd_HHmmss_fff') + '.' + $token.Substring(0,8))
    $pendingReboot = $false

    try {
        # Stage on the same volume/directory so ReplaceFile/MoveFile is atomic.
        try {
            [IO.File]::Copy($SourcePath, $stagedPath, $false)
        }
        catch {
            throw "Cannot stage elish_d3d11umd.dll in '$destinationDirectory'. The installer must be elevated; Win32/HResult=$('{0:X8}' -f $_.Exception.HResult): $($_.Exception.Message)"
        }
        $stagedHash = (Get-FileHash -LiteralPath $stagedPath -Algorithm SHA256).Hash
        if ($stagedHash -ne $sourceHash) { throw "Staged UMD hash mismatch: expected $sourceHash, got $stagedHash" }

        if (Test-Path -LiteralPath $DestinationPath -PathType Leaf) {
            try {
                [IO.File]::Replace($stagedPath, $DestinationPath, $backupPath, $true)
                $installedHash = (Get-FileHash -LiteralPath $DestinationPath -Algorithm SHA256).Hash
                if ($installedHash -ne $sourceHash) {
                    throw "Atomic replacement completed but destination hash mismatch: $installedHash"
                }
                $script:RebootRequired = $true
                $script:RebootDrivers.Add('elish_d3d11umd.dll')
                Write-Host "  -> [原子替换成功] 文件已更新；为确保 DWM/驱动宿主重新加载新 UMD，请重启 Windows。旧文件备份：$backupPath" -ForegroundColor Green
                return [pscustomobject]@{ RebootRequired = $true; DeferredReboot = $false; AlreadyCurrent = $false; BackupPath = $backupPath; Hash = $sourceHash }
            }
            catch {
                $replaceError = $_
                $nativeCode = [int]($replaceError.Exception.HResult -band 0xFFFF)
                if ($nativeCode -notin @(32, 33, 1175, 1176, 1177)) {
                    throw "Atomic replacement failed (Win32=$nativeCode): $($replaceError.Exception.Message)"
                }
                Write-Warning "elish_d3d11umd.dll 正被系统/进程占用 (Win32=$nativeCode)，将安排重启时替换。"
                try {
                    [IO.File]::Copy($DestinationPath, $backupPath, $false)
                    $backupHash = (Get-FileHash -LiteralPath $backupPath -Algorithm SHA256).Hash
                    if ($backupHash -ne $currentHash) {
                        Remove-Item -LiteralPath $backupPath -Force -ErrorAction SilentlyContinue
                        Write-Warning '旧版 UMD 备份校验失败；继续安排替换，但未保留可用备份。'
                    }
                }
                catch {
                    Write-Warning "无法复制旧版 UMD 备份：$($_.Exception.Message)"
                }
            }

            # MOVEFILE_REPLACE_EXISTING | MOVEFILE_DELAY_UNTIL_REBOOT.
            # The staged file is adjacent to the destination and remains available until reboot.
            $scheduled = [ElishAtomicUmdNative]::MoveFileEx($stagedPath, $DestinationPath, [uint32]0x5)
            if (-not $scheduled) {
                $code = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
                throw ([ComponentModel.Win32Exception]::new($code, "MoveFileEx failed scheduling UMD replacement"))
            }
            $pendingReboot = $true
            $script:RebootRequired = $true
            $script:RebootDrivers.Add('elish_d3d11umd.dll')
            Write-Warning "已安排重启时原子替换 elish_d3d11umd.dll；请重启 Windows 后生效。临时文件：$stagedPath"
            return [pscustomobject]@{ RebootRequired = $true; DeferredReboot = $true; AlreadyCurrent = $false; BackupPath = $backupPath; Hash = $sourceHash }
        }
        else {
            [IO.File]::Move($stagedPath, $DestinationPath)
            $installedHash = (Get-FileHash -LiteralPath $DestinationPath -Algorithm SHA256).Hash
            if ($installedHash -ne $sourceHash) { throw "New UMD destination hash mismatch: $installedHash" }
            $script:RebootRequired = $true
            $script:RebootDrivers.Add('elish_d3d11umd.dll')
            Write-Host '  -> [原子安装成功] elish_d3d11umd.dll 已安装；请重启 Windows 后使用新版本。' -ForegroundColor Green
            return [pscustomobject]@{ RebootRequired = $true; DeferredReboot = $false; AlreadyCurrent = $false; BackupPath = $null; Hash = $sourceHash }
        }
    }
    finally {
        if (-not $pendingReboot -and (Test-Path -LiteralPath $stagedPath -PathType Leaf)) {
            Remove-Item -LiteralPath $stagedPath -Force -ErrorAction SilentlyContinue
        }
    }
}

if ($OnlyD3D11Umd) {
    $ErrorActionPreference = 'Stop'
    $nativeUmdSource = Join-Path $DrvDir '16_elish-rgpu\system32\elish_d3d11umd.dll'
    $nativeUmdDestination = Join-Path $env:SystemRoot 'System32\elish_d3d11umd.dll'
    $installResult = Install-AtomicD3D11UmdFile -SourcePath $nativeUmdSource -DestinationPath $nativeUmdDestination
    if ($installResult.RebootRequired -and $installResult.DeferredReboot) {
        Write-Host '本次仅更新 ARM64 D3D11 UMD；目标 DLL 被占用，已安排在下次启动时替换。请重启 Windows 生效。未触碰 KMD、Turnip ICD 或其他 DLL。' -ForegroundColor Yellow
    }
    elseif ($installResult.RebootRequired) {
        Write-Host '本次仅更新 ARM64 D3D11 UMD；文件已原子替换。请重启 Windows，使 DWM/驱动宿主重新加载新 DLL。未触碰 KMD、Turnip ICD 或其他 DLL。' -ForegroundColor Yellow
    }
    else {
        Write-Host '目标 ARM64 D3D11 UMD 已是当前版本；没有文件需要替换，也没有触碰 KMD。' -ForegroundColor Green
    }
    return
}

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
        Write-Host "  -> [无新增更改] $relName" -ForegroundColor DarkGray
    } else {
        Write-Warning "  -> [失败] $relName 安装返回码 $code"
    }
    return $code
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

function Test-ElishSlpiFirmwareSet([string]$Directory) {
    # Match Sources\elish-sensors\elish_slpi.c exactly:
    # ELF32 header; e_phnum at byte 44; program headers start at byte 52;
    # for each PT_LOAD entry i with mem_size != 0 and the same vendor-flag
    # exclusion, the driver opens slpi.bXX when file_size != 0.
    $mdtPath = Join-Path $Directory 'slpi.mdt'
    if (-not (Test-Path -LiteralPath $mdtPath -PathType Leaf)) { return $false }
    try {
        $bytes = [IO.File]::ReadAllBytes($mdtPath)
        if ($bytes.Length -lt 64 -or $bytes.Length -gt (8 * 1024 * 1024)) { return $false }
        if ($bytes[0] -ne 0x7F -or $bytes[1] -ne 0x45 -or $bytes[2] -ne 0x4C -or $bytes[3] -ne 0x46) { return $false }
        # Current loader expects ELF32, little-endian and a fixed ELF32 header layout.
        if ($bytes[4] -ne 1 -or $bytes[5] -ne 1) { return $false }
        $phnum = [BitConverter]::ToUInt16($bytes, 44)
        if ($phnum -eq 0 -or (52 + (32 * [int]$phnum)) -gt $bytes.Length) { return $false }
        $segmentCount = 0
        for ($i = 0; $i -lt $phnum; $i++) {
            $p = 52 + (32 * [int]$i)
            $type = [BitConverter]::ToUInt32($bytes, $p)
            $flags = [BitConverter]::ToUInt32($bytes, $p + 24)
            $fileSize = [BitConverter]::ToUInt32($bytes, $p + 16)
            $memSize = [BitConverter]::ToUInt32($bytes, $p + 20)
            if ($type -ne 1 -or (($flags -band (7 -shl 24)) -eq (2 -shl 24)) -or $memSize -eq 0) { continue }
            if ($fileSize -eq 0) { continue }
            # elish_slpi.c formats the segment index as exactly two decimal digits.
            if ($i -gt 99) { return $false }
            $segmentCount++
            $segmentName = 'slpi.b{0:D2}' -f $i
            $segmentPath = Join-Path $Directory $segmentName
            if (-not (Test-Path -LiteralPath $segmentPath -PathType Leaf)) { return $false }
            $segment = Get-Item -LiteralPath $segmentPath
            if ([UInt64]$segment.Length -ne [UInt64]$fileSize -or $segment.Length -gt (8 * 1024 * 1024)) { return $false }
        }
        return ($segmentCount -gt 0)
    } catch {
        Write-Warning "Unable to validate SLPI firmware in '$Directory': $($_.Exception.Message)"
        return $false
    }
}

Write-Host "=== 3. Installing Xiaomi Pad 5 Pro driver INFs (GPS, Torch and rgpu are handled separately) ===" -ForegroundColor Cyan
if (Test-Path $DrvDir) {
    foreach ($driverPackage in (Get-ChildItem $DrvDir -Directory | Sort-Object Name)) {
        if ($driverPackage.Name -match 'elish-gps$|elish-torch$|elish-rgpu$') { continue }
        if ($driverPackage.Name -eq '09_elish-sensors') {
            $sensorSource = Join-Path $FwDir 'elish-sensors'
            $sensorTarget = Join-Path $env:SystemRoot 'System32\drivers\elish-sensors'
            $sourceReady = Test-ElishSlpiFirmwareSet $sensorSource
            $targetReady = Test-ElishSlpiFirmwareSet $sensorTarget
            if (-not $sourceReady -and -not $targetReady) {
                Write-Warning 'Skipping 09_elish-sensors: slpi.mdt is missing/invalid or one or more slpi.bXX segments referenced by its ELF program headers are absent. Supply the complete official Elish SLPI firmware set before installing sensor support/automatic rotation.'
                continue
            }
            # FastRPC synthesizes a default Elish sns_reg_config in memory when the
            # vendor file is absent. Prepare persistence directories for runtime writes;
            # do not make sns_reg.conf a firmware/install gate.
            $sensorPersistDirs = @(
                (Join-Path $sensorTarget 'persist_sensors'),
                (Join-Path $sensorTarget 'persist_sensors\registry'),
                (Join-Path $sensorTarget 'persist_sensors\registry\config'),
                (Join-Path $sensorTarget 'persist_sensors\registry\registry')
            )
            foreach ($persistDir in $sensorPersistDirs) {
                New-Item -ItemType Directory -Path $persistDir -Force | Out-Null
            }
            Write-Host 'SLPI firmware is complete; FastRPC default sns_reg_config is available and sensor persistence directories are prepared.' -ForegroundColor DarkGray
        }
        foreach ($inf in (Get-ChildItem $driverPackage.FullName -Filter '*.inf' -Recurse | Sort-Object FullName)) {
            Install-InfPackage -InfPath $inf.FullName -StageOnlyMode:$StageOnly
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

Write-Host "=== 5b. Installing 16_elish-rgpu (Adreno 650 WDDM v2 + DXVK D3D11 / Turnip) ===" -ForegroundColor Cyan
$rgpuDir = Join-Path $DrvDir "16_elish-rgpu"
if ((Test-Path $rgpuDir) -and (Test-Path (Join-Path $rgpuDir "elishrgpu.inf"))) {
    # Keep package-side copies out of Windows until pnputil has staged the INF.
    function Copy-LockedSafe($srcDir, $dstDir, [string[]]$ExcludeNames = @()) {
        New-Item -ItemType Directory -Path $dstDir -Force | Out-Null
        Get-ChildItem $srcDir -File | Where-Object { $_.Name -notin $ExcludeNames } | ForEach-Object {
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
    $system32Src = Join-Path $rgpuDir "system32"
    $syswow64Src = Join-Path $rgpuDir "syswow64"

    # Validate the complete signed KMD + firmware + UMD/ICD payload before any
    # PnP node is created or a package is staged. A partial install is unsafe.
    $rgpuInf = Join-Path $rgpuDir "elishrgpu.inf"
    $rgpuSys = Join-Path $rgpuDir "elishrgpu.sys"
    $partialGpuMarker = Join-Path $rgpuDir "GPU_PACKAGE_INCOMPLETE.txt"
    if (Test-Path -LiteralPath $partialGpuMarker -PathType Leaf) {
        $partialDetails = Get-Content -LiteralPath $partialGpuMarker -ErrorAction SilentlyContinue
        throw "elish-rgpu package is an intentionally partial component build and is not installable yet. Build the missing DXVK/Turnip component(s) first. Details: $($partialDetails -join '; ')"
    }
    $requiredGpuFiles = @(
        $rgpuInf,
        $rgpuSys,
        (Join-Path $rgpuDir "elishrgpu.cat"),
        (Join-Path $rgpuDir "a650_gmu.bin"),
        (Join-Path $rgpuDir "a650_sqe.fw"),
        (Join-Path $rgpuDir "a650_zap.elf"),
        (Join-Path $system32Src "elish_d3d11umd.dll"),
        (Join-Path $system32Src "elish_d3d11umd_x64.dll"),
        (Join-Path $system32Src "vulkan_freedreno.dll"),
        (Join-Path $system32Src "vulkan_freedreno_x64.dll"),
        (Join-Path $system32Src "freedreno_icd.aarch64.json"),
        (Join-Path $system32Src "freedreno_icd.x64.json"),
        (Join-Path $syswow64Src "elish_d3d11umd_x86.dll"),
        (Join-Path $syswow64Src "vulkan_freedreno_x86.dll"),
        (Join-Path $syswow64Src "freedreno_icd.x86.json")
    )
    $missingGpuFiles = @($requiredGpuFiles | Where-Object { -not (Test-Path -LiteralPath $_) })
    if ($missingGpuFiles.Count -gt 0) {
        throw "elish-rgpu package incomplete. Run Install\build-all.ps1 -Only 16_elish-rgpu -BuildMesa. Missing: $($missingGpuFiles -join ', ')"
    }
    # Validate that each ICD manifest points to the matching sibling DLL. The paths are
    # intentionally relative to the manifest directory, as defined by the Vulkan loader.
    $icdChecks = @(
        @{ Json = (Join-Path $system32Src 'freedreno_icd.aarch64.json'); Arch = '64'; Library = 'vulkan_freedreno.dll'; Dir = $system32Src },
        @{ Json = (Join-Path $system32Src 'freedreno_icd.x64.json'); Arch = '64'; Library = 'vulkan_freedreno_x64.dll'; Dir = $system32Src },
        @{ Json = (Join-Path $syswow64Src 'freedreno_icd.x86.json'); Arch = '32'; Library = 'vulkan_freedreno_x86.dll'; Dir = $syswow64Src }
    )
    foreach ($check in $icdChecks) {
        try { $manifest = Get-Content -LiteralPath $check.Json -Raw | ConvertFrom-Json -ErrorAction Stop }
        catch { throw "Invalid Vulkan ICD JSON: $($check.Json) : $($_.Exception.Message)" }
        $expectedPath = ".\$($check.Library)"
        if ($manifest.ICD.library_path -ne $expectedPath -or $manifest.ICD.library_arch -ne $check.Arch) {
            throw "Vulkan ICD manifest architecture mismatch: $($check.Json) must map to $expectedPath (arch $($check.Arch)); got '$($manifest.ICD.library_path)' (arch '$($manifest.ICD.library_arch)'). Rebuild the Turnip component."
        }
        if (-not (Test-Path -LiteralPath (Join-Path $check.Dir $check.Library) -PathType Leaf)) {
            throw "Vulkan ICD library missing beside its manifest: $(Join-Path $check.Dir $check.Library)"
        }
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

    # f675: the Venus video decoder driver is a root-enumerated software device as well.
    # pnputil only stages the package - a ROOT\ device has to be created explicitly with
    # SetupAPI, otherwise the driver is never loaded and \\.\QcomIris never appears.
    $venusDev = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.HardwareID -contains "ROOT\ELISHVENUS" }
    if (-not $venusDev) {
        Add-Type -TypeDefinition 'using System;using System.Runtime.InteropServices;public class ElishVenusDev{[StructLayout(LayoutKind.Sequential)]public struct D{public uint s;public Guid g;public uint i;public IntPtr r;}[DllImport("setupapi.dll",SetLastError=true)]public static extern IntPtr SetupDiCreateDeviceInfoList(ref Guid g,IntPtr h);[DllImport("setupapi.dll",CharSet=CharSet.Unicode,SetLastError=true)]public static extern bool SetupDiCreateDeviceInfoW(IntPtr l,string n,ref Guid g,string d,IntPtr h,uint f,ref D o);[DllImport("setupapi.dll",CharSet=CharSet.Unicode,SetLastError=true)]public static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr l,ref D o,uint p,byte[] b,uint sz);[DllImport("setupapi.dll",SetLastError=true)]public static extern bool SetupDiCallClassInstaller(uint f,IntPtr l,ref D o);[DllImport("setupapi.dll")]public static extern bool SetupDiDestroyDeviceInfoList(IntPtr l);}' -ErrorAction SilentlyContinue
        $dv = [Guid]"{4d36e97d-e325-11ce-bfc1-08002be10318}"
        $vh = [ElishVenusDev]::SetupDiCreateDeviceInfoList([ref]$dv, [IntPtr]::Zero)
        $vd = New-Object ElishVenusDev+D; $vd.s = [Runtime.InteropServices.Marshal]::SizeOf($vd)
        [void][ElishVenusDev]::SetupDiCreateDeviceInfoW($vh, "ELISHVENUS", [ref]$dv, "Xiaomi Pad 5 Pro Venus Video Decoder", [IntPtr]::Zero, 1, [ref]$vd)
        $vb = [Text.Encoding]::Unicode.GetBytes("ROOT\ELISHVENUS`0`0")
        [void][ElishVenusDev]::SetupDiSetDeviceRegistryPropertyW($vh, [ref]$vd, 1, $vb, $vb.Length)
        [void][ElishVenusDev]::SetupDiCallClassInstaller(0x19, $vh, [ref]$vd)
        [void][ElishVenusDev]::SetupDiDestroyDeviceInfoList($vh)
        Write-Host "  -> [OK] created ROOT\ELISHVENUS" -ForegroundColor Green
    }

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

    Write-Host ("  [DriverStore] 检测到 {0} 个 elishrgpu.inf 包" -f $allOems.Count) -ForegroundColor Cyan
    foreach ($entry in $allOems) {
        $isActive = ($activeInf -and ($entry.Pub -ieq $activeInf))
        $tag = if ($isActive) { "当前活动" } else { "待清理" }
        Write-Host ("    - {0} | 版本={1} [{2}]" -f $entry.Pub, $(if ($entry.Ver) { $entry.Ver } else { "未知" }), $tag) -ForegroundColor DarkGray
        if (-not $isActive) {
            $delOut = & pnputil.exe /delete-driver $entry.Pub /force 2>&1
            if ($LASTEXITCODE -eq 0) {
                Write-Host ("      -> [已清理] {0}" -f $entry.Pub) -ForegroundColor Green
            } else {
                Write-Host ("      -> [清理失败 exit={0}] {1}: {2}" -f $LASTEXITCODE, $entry.Pub, ($delOut -join " ")) -ForegroundColor Yellow
            }
        }
    }

    # 4) 若已有运行中的 elishrgpu 则仅暂存新包（避免触发在线 StopDevice 导致 0x101 蓝屏）；首次全新安装时允许按 $StageOnly 绑定
    $rgpuInstallExit = 2
    if (Test-Path $rgpuInf) {
        $rgpuStageOnly = if ($activeInf) { $true } else { [bool]$StageOnly }
        $rgpuInstallExit = Install-InfPackage -InfPath $rgpuInf -StageOnlyMode:$rgpuStageOnly
    }

    if ($rgpuInstallExit -in @(0, 259, 3010, 1641)) {
        # The native ARM64 D3D11 UMD is replaced via ReplaceFile (atomic) or a checked
        # MoveFileEx reboot operation. Do not let the generic copy helper rename it to .new.
        Copy-LockedSafe $system32Src "C:\Windows\System32" @('elish_d3d11umd.dll')
        Copy-LockedSafe $syswow64Src "C:\Windows\SysWOW64"
        $nativeUmdResult = Install-AtomicD3D11UmdFile -SourcePath (Join-Path $system32Src 'elish_d3d11umd.dll') -DestinationPath (Join-Path $env:SystemRoot 'System32\elish_d3d11umd.dll')

        # Register D3D11 UMD names for native ARM64, x64 emulation and x86 WOW.
        $adapterClass = "HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"
        Get-ChildItem $adapterClass -ErrorAction SilentlyContinue | ForEach-Object {
            $adapter = Get-ItemProperty -Path $_.PSPath -ErrorAction SilentlyContinue
            if ($adapter.DriverDesc -eq "Qualcomm Adreno 650 (elish)") {
                $nativeUmd = @("elish_d3d11umd.dll", "elish_d3d11umd.dll", "elish_d3d11umd.dll", "elish_d3d11umd.dll")
                $x64Umd = @("elish_d3d11umd_x64.dll", "elish_d3d11umd_x64.dll", "elish_d3d11umd_x64.dll", "elish_d3d11umd_x64.dll")
                $x86Umd = @("elish_d3d11umd_x86.dll", "elish_d3d11umd_x86.dll", "elish_d3d11umd_x86.dll", "elish_d3d11umd_x86.dll")
                $adapterRegPath = $_.PSPath
                try {
                    Set-ItemProperty -Path $adapterRegPath -Name "UserModeDriverName" -Value $nativeUmd -Type MultiString -ErrorAction Stop
                    Set-ItemProperty -Path $adapterRegPath -Name "UserModeDriverNameX64" -Value $x64Umd -Type MultiString -ErrorAction Stop
                    Set-ItemProperty -Path $adapterRegPath -Name "UserModeDriverNameWow" -Value $x86Umd -Type MultiString -ErrorAction Stop
                }
                catch {
                    throw "Cannot register Elish D3D11 UMD names in adapter class registry key '$adapterRegPath'. Verify elevation and registry ACL: $($_.Exception.Message)"
                }
                # The previous D3D10/Zink path is no longer registered; no OpenGL UMD is shipped.
                foreach ($legacyName in @("OpenGLDriverName", "OpenGLDriverNameWoW", "OpenGLFlags", "OpenGLFlagsWoW", "OpenGLVersion", "OpenGLVersionWoW")) {
                    Remove-ItemProperty -Path $_.PSPath -Name $legacyName -ErrorAction SilentlyContinue
                }
            }
        }

        # Vulkan loader manifests: native ARM64 + x64 in the 64-bit hive,
        # x86 in WOW6432Node. library_path is relative to each manifest directory.
        $vk64Drivers = "HKLM:\SOFTWARE\Khronos\Vulkan\Drivers"
        $vk32Drivers = "HKLM:\SOFTWARE\WOW6432Node\Khronos\Vulkan\Drivers"
        New-Item -Path $vk64Drivers -Force -ErrorAction Stop | Out-Null
        New-Item -Path $vk32Drivers -Force -ErrorAction Stop | Out-Null

        # Remove only the exact legacy Vulkan manifest value names from the retired D3D10/Zink package.
        # Old files may remain on disk temporarily, but the new loader must not enumerate old ICDs.
        $legacyVulkanManifestPaths = @(
            (Join-Path $env:SystemRoot 'System32\drivers\elish-gpu\vk\elish_icd.json'),
            (Join-Path $env:SystemRoot 'System32\drivers\elish-gpu\vk64\elish_icd_x64.json')
        )
        foreach ($legacyManifest in $legacyVulkanManifestPaths) {
            Remove-ItemProperty -Path $vk64Drivers -Name $legacyManifest -ErrorAction SilentlyContinue
            Remove-ItemProperty -Path $vk32Drivers -Name $legacyManifest -ErrorAction SilentlyContinue
        }
        New-ItemProperty -Path $vk64Drivers -Name "C:\Windows\System32\freedreno_icd.aarch64.json" -Value 0 -PropertyType DWord -Force -ErrorAction Stop | Out-Null
        New-ItemProperty -Path $vk64Drivers -Name "C:\Windows\System32\freedreno_icd.x64.json" -Value 0 -PropertyType DWord -Force -ErrorAction Stop | Out-Null
        New-ItemProperty -Path $vk32Drivers -Name "C:\Windows\SysWOW64\freedreno_icd.x86.json" -Value 0 -PropertyType DWord -Force -ErrorAction Stop | Out-Null

        Write-Host "  -> DXVK D3D11 UMD + Turnip Vulkan ICD installed (ARM64/x64/x86)." -ForegroundColor Green
    } else {
        Write-Warning "  -> elish-rgpu KMD installation was not successful; skipped UMD/Vulkan copy and registration."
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
                Write-Host ("  -> [驱动映像已更新，重启后生效] {0} (SHA256={1} -> {2})" -f $newImagePath, $(if ($activeHash) { $activeHash.Substring(0,12) } else { "未知" }), $newHash.Substring(0,12)) -ForegroundColor Yellow
            } else {
                Write-Host ("  -> [无需变更] 活动驱动映像与新包一致 ({0})" -f $newHash.Substring(0,12)) -ForegroundColor Green
            }
        } else {
            Write-Warning ("  -> [WARN] 未在 DriverStore 中找到 SHA256={0} 的新 elishrgpu.sys" -f $newHash.Substring(0,12))
        }
    }

    $rgpuParams = "HKLM:\SYSTEM\CurrentControlSet\Services\elishrgpu\Parameters"
    if (-not (Test-Path $rgpuParams)) { New-Item -Path $rgpuParams -Force | Out-Null }
    # UmdAllow was the process whitelist of the old elishumd (Mesa) OpenAdapter gate.  The
    # current stack (elish_d3d11umd.dll, DXVK + Turnip) has no such gate: every D3D11 process
    # uses the driver.  Remove the stale value so it cannot confuse diagnostics.
    Remove-ItemProperty -Path $rgpuParams -Name "UmdAllow" -ErrorAction SilentlyContinue
    if (-not (Get-ItemProperty -Path $rgpuParams -Name "DisplayEnable" -ErrorAction SilentlyContinue)) {
        New-ItemProperty -Path $rgpuParams -Name "DisplayEnable" -Value 0 -PropertyType DWord -Force | Out-Null
    }
    Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\0*" -ErrorAction SilentlyContinue |
        Where-Object { $_.DriverDesc -eq "Qualcomm Adreno 650 (elish)" } | ForEach-Object {
        }

    # Re-apply the persisted display-ownership choice after driver staging/update.
    # Default DisplayEnable=0 is untouched; when the user explicitly selected 1,
    # make sure BasicDisplay remains disabled for the next boot.
    $displayMode = (Get-ItemProperty -Path $rgpuParams -Name "DisplayEnable" -ErrorAction SilentlyContinue).DisplayEnable
    $basicSaved = (Get-ItemProperty -Path $rgpuParams -Name "BasicDisplayStartSaved" -ErrorAction SilentlyContinue).BasicDisplayStartSaved
    $basicRestoreUnknown = (Get-ItemProperty -Path $rgpuParams -Name "BasicDisplayStartRestoreUnknown" -ErrorAction SilentlyContinue).BasicDisplayStartRestoreUnknown
    $gpuModeScript = Join-Path $ScrDir "elish-gpu.ps1"
    if ($displayMode -eq 1) {
        if ((Test-Path $rgpuSvcKey) -and (Test-Path $gpuModeScript)) {
            try {
                & $gpuModeScript -Action display-on
                Write-Host "  -> [GPU Display] 已确认 DisplayEnable=1 / BasicDisplay Start=4；重启后应用。" -ForegroundColor Cyan
            } catch {
                Write-Warning "  -> GPU Display 配置未能自动核实：$($_.Exception.Message)"
            }
        } else {
            Write-Warning "  -> DisplayEnable=1，但 elishrgpu 服务尚未创建或脚本缺失；请完成驱动安装/重启后运行 elish-gpu.ps1 display-on。"
        }
    } elseif (($basicSaved -eq 1 -or $basicRestoreUnknown -eq 1) -and (Test-Path $gpuModeScript) -and (Test-Path $rgpuSvcKey)) {
        try { & $gpuModeScript -Action display-off } catch {
            Write-Warning "  -> BasicDisplay 原始启动状态恢复失败：$($_.Exception.Message)"
        }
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
    Write-Host "以下驱动需要重启后生效：" -ForegroundColor Yellow
    $script:RebootDrivers | Select-Object -Unique | ForEach-Object { Write-Host "  - $_" -ForegroundColor Yellow }
} else {
    Write-Host "驱动安装步骤已完成，无需重启。" -ForegroundColor Green
}

if ($AutoRebootSeconds -gt 0) {
    Write-Host "`n将在 $AutoRebootSeconds 秒后自动重启；按任意键或 Ctrl+C 取消..." -ForegroundColor Cyan
    $cancelled = $false
    for ($sec = $AutoRebootSeconds; $sec -gt 0; $sec--) {
        Write-Host "`r剩余 $sec 秒...   " -NoNewline -ForegroundColor Yellow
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
        Write-Host "已取消自动重启。" -ForegroundColor Green
    } else {
        Write-Host "正在重启平板..." -ForegroundColor Yellow
        Restart-Computer -Force
    }
} elseif ($script:RebootRequired -and -not $NoRebootPrompt) {
    $ans = Read-Host "`n驱动需要重启才能生效，是否现在重启？(Y/N)"
    if ($ans -match '^[Yy]$') {
        Restart-Computer -Force
    }
}
