# Build the Elish SM8250 / Adreno 650 WDDM KMD from the migrated DXVK-v2 ABI
# while retaining Elish's existing GPU boot, SMMU, GMU/HFI and command processor.
[CmdletBinding()]
param(
    [string]$Out = "$PSScriptRoot\out",
    [string]$SignThumbprint = '',
    [string]$WdkRoot = 'C:\Program Files (x86)\Windows Kits\10',
    [string]$WdkVersion = '10.0.28000.0',
    [string]$VsMsvcRoot = 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Tools\MSVC',
    [string]$PackageDirectory = ''
)
$ErrorActionPreference = 'Stop'

$wdk = $WdkRoot
$kit = $WdkVersion
$vs = $VsMsvcRoot
if (-not (Test-Path (Join-Path $wdk "Include\$kit\km\ntddk.h"))) { throw "WDK kernel headers missing: $wdk\Include\$kit" }
if (-not (Test-Path (Join-Path $wdk "Lib\$kit\km\arm64\ntoskrnl.lib"))) { throw "WDK ARM64 libraries missing: $wdk\Lib\$kit\km\arm64" }
if (-not (Test-Path $vs)) { throw "Visual Studio MSVC compiler directory missing: $vs" }
$msvc = Get-ChildItem $vs -Directory | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
if (-not $msvc) { throw "No MSVC toolset found under $vs" }
$bin = Join-Path $msvc.FullName 'bin\Hostx64\arm64'
foreach ($tool in @('cl.exe','link.exe','armasm64.exe')) {
    if (-not (Test-Path (Join-Path $bin $tool))) { throw "Required MSVC tool missing: $(Join-Path $bin $tool)" }
}
if ([string]::IsNullOrWhiteSpace($PackageDirectory)) { $pkg = Join-Path $Out 'package-r' } else { $pkg = $PackageDirectory }
New-Item -ItemType Directory -Force -Path (Join-Path $Out 'obj'), $pkg | Out-Null

$inc = @(
    "$wdk\Include\$kit\km", "$wdk\Include\$kit\km\crt",
    "$wdk\Include\$kit\shared", "$wdk\Include\$kit\um",
    "$PSScriptRoot", "$PSScriptRoot\kmd\wddm"
)
$defs = @(
    '_ARM64_', 'ARM64', '_WIN64', 'STD_CALL', 'CONDITION_HANDLING=1', 'NT_INST=0',
    'WIN32=100', '_NT1X_=100', 'WINNT=1', '_WIN32_WINNT=0x0A00', 'WINVER=0x0A00',
    'NTDDI_VERSION=0x0A000008', 'POOL_NX_OPTIN=1', '_USE_DECLSPECS_FOR_SAL=1',
    'DXGKDDI_INTERFACE_VERSION=0x5023', 'ELISH_KERNEL_MODE'
)
$clArgs = @('/nologo','/c','/kernel','/Zi','/W4','/WX','/O2','/Oy-','/GS-','/Gy','/GF',
    '/Zp8','/Zc:wchar_t-','/Zc:forScope','/Zc:inline','/fp:precise','/Qspectre',
    '/wd4146','/wd4214','/wd4201','/wd4324','/FS',"/Fd$Out\elishrgpu.pdb") +
    ($defs | ForEach-Object { "/D$_" }) + ($inc | ForEach-Object { "/I$_" })

$obj = @()
$kmdSource = Join-Path $PSScriptRoot 'kmd\wddm\elishgpu.c'
& (Join-Path $bin 'cl.exe') @clArgs "/Fo$(Join-Path $Out 'obj\elishgpu.obj')" $kmdSource
if ($LASTEXITCODE -ne 0) { throw 'cl failed on migrated kmd/wddm/elishgpu.c' }
$obj += (Join-Path $Out 'obj\elishgpu.obj')

foreach ($src in @('msm_bo_sync.c')) {
    $sourcePath = Join-Path $PSScriptRoot "kmd\wddm\$src"
    $objectPath = Join-Path $Out ("obj\" + [IO.Path]::GetFileNameWithoutExtension($src) + '.obj')
    & (Join-Path $bin 'cl.exe') @clArgs "/Fo$objectPath" $sourcePath
    if ($LASTEXITCODE -ne 0) { throw "cl failed on kmd/wddm/$src" }
    $obj += $objectPath
}

# Elish-specific A650 hardware backend: deliberately keep the existing
# SM8250 implementation. This preserves Elish GMU, HFI, SMMU, firmware and OPP policy.
foreach ($src in @('gpu_boot.c','gmu_fw.c','gmu_boot.c','gmu_hfi.c','gpu_smmu.c','gmu_run.c','gpu_cp.c','gmu_dcvs_compat.c')) {
    $objectPath = Join-Path $Out ("obj\" + [IO.Path]::GetFileNameWithoutExtension($src) + '.obj')
    & (Join-Path $bin 'cl.exe') @clArgs '/wd4996' '/wd4068' "/Fo$objectPath" (Join-Path $PSScriptRoot $src)
    if ($LASTEXITCODE -ne 0) { throw "cl failed on $src" }
    $obj += $objectPath
}
$smcObj = Join-Path $Out 'obj\smc.obj'
& (Join-Path $bin 'armasm64.exe') -nologo (Join-Path $PSScriptRoot 'smc.asm') -o $smcObj
if ($LASTEXITCODE -ne 0) { throw 'armasm64 failed on smc.asm' }
$obj += $smcObj

$lib = Join-Path $wdk "Lib\$kit\km\arm64"
& (Join-Path $bin 'link.exe') /nologo /DRIVER /SUBSYSTEM:NATIVE,10.00 /ENTRY:DriverEntry /MACHINE:ARM64 `
    /NODEFAULTLIB /INCREMENTAL:NO /RELEASE /OPT:REF /OPT:ICF /DEBUG `
    /MERGE:_TEXT=.text /MERGE:_PAGE=PAGE /SECTION:INIT,d `
    /IGNORE:4198,4010,4037,4039,4065,4070,4078,4087,4089,4221,4108,4088,4218,4235 `
    "/LIBPATH:$lib" "/OUT:$pkg\elishrgpu.sys" "/PDB:$Out\elishrgpu.pdb" `
    BufferOverflowFastFailK.lib ntoskrnl.lib hal.lib displib.lib ntstrsafe.lib libcntpr.lib @obj
if ($LASTEXITCODE -ne 0) { throw 'link failed for Elish elishgpu KMD' }

# The INF now carries only the KMD and Elish A650 firmware; all UMD/ICD files
# are installed by install-all.ps1 from the package's system32/syswow64 folders.
$infText = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'elishrgpu.inf')).Replace('$ARCH$', 'arm64')
[IO.File]::WriteAllText((Join-Path $pkg 'elishrgpu.inf'), $infText, [Text.Encoding]::ASCII)
$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$firmwareDir = Join-Path $repoRoot 'Platform\Drivers\16_elish-rgpu'
foreach ($firmware in @('a650_gmu.bin','a650_sqe.fw','a650_zap.elf')) {
    $source = Join-Path $firmwareDir $firmware
    $destination = Join-Path $pkg $firmware
    if (-not (Test-Path $source) -and -not (Test-Path $destination)) { throw "Required Elish A650 firmware missing: $source" }
    if ((Test-Path $source) -and -not ([IO.Path]::GetFullPath($source).Equals([IO.Path]::GetFullPath($destination), [StringComparison]::OrdinalIgnoreCase))) {
        Copy-Item $source $destination -Force
    }
}
if ($SignThumbprint) {
    $sign = Join-Path $wdk "bin\$kit\x64\signtool.exe"
    & $sign sign /fd SHA256 /sha1 $SignThumbprint (Join-Path $pkg 'elishrgpu.sys')
    if ($LASTEXITCODE -ne 0) { throw 'signtool failed to sign elishrgpu.sys' }
}
Get-ChildItem $pkg -File -Recurse | ForEach-Object {
    '{0,-44} {1,10} {2}' -f $_.FullName.Substring($pkg.Length + 1), $_.Length, (Get-FileHash $_.FullName -Algorithm SHA256).Hash.Substring(0,16)
}
Write-Host 'ELISH_GPU_KMD_BUILD_OK' -ForegroundColor Green
