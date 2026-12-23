[CmdletBinding()]
param(
    [switch]$Force,
    [switch]$ForceMesaSource,
    [switch]$CleanBuildDirectories,
    [string]$OutputDirectory = '',
    [string]$MesaArchiveUrl = 'https://archive.mesa3d.org/mesa-26.2.7.tar.xz',
    [string]$LlvmBin = $(if ($env:ELISH_LLVM_MINGW_BIN) { $env:ELISH_LLVM_MINGW_BIN } else { 'D:\Tools\llvm-mingw\bin' }),
    [string]$WdkIncludeRoot = 'C:\Program Files (x86)\Windows Kits\10\Include',
    [string]$GlslangExe = $(if ($env:ELISH_GLSLANG_EXE) { $env:ELISH_GLSLANG_EXE } elseif ($env:VULKAN_SDK -and (Test-Path (Join-Path $env:VULKAN_SDK 'Bin\glslangValidator.exe'))) { Join-Path $env:VULKAN_SDK 'Bin\glslangValidator.exe' } else { 'D:\Tools\glslang\bin\glslang.exe' }),
    [string]$Msys2Root = 'C:\msys64',
    [string]$PythonExe = 'python.exe',
    [int]$Jobs = 0,
    [ValidateSet('All', 'Turnip', 'DXVK')]
    [string[]]$Components = @('All'),
    [ValidateSet('All', 'elish_d3d11umd.dll', 'elish_d3d11umd_x64.dll', 'elish_d3d11umd_x86.dll')]
    [string]$OnlyDxvkDll = 'All',
    [switch]$RunHostTests
)

# This is a Windows-native build. No WSL, Ubuntu, Linux VM, or Linux filesystem is used.
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0

$componentSelection = @($Components | Select-Object -Unique)
if ($componentSelection -contains 'All') {
    $BuildTurnip = $true
    $BuildDxvk = $true
    $componentSelection = @('Turnip', 'DXVK')
}
else {
    $BuildTurnip = $componentSelection -contains 'Turnip'
    $BuildDxvk = $componentSelection -contains 'DXVK'
}
if (-not $BuildTurnip -and -not $BuildDxvk) {
    throw 'Select at least one component: -Components All, Turnip, or DXVK.'
}

$allDxvkBuilds = @(
    @{ Arch = 'arm64'; Prefix = 'aarch64-w64-mingw32'; Name = 'elish_d3d11umd'; Def = 'elish_d3d11umd.def'; ExtraLd = '' },
    @{ Arch = 'x64'; Prefix = 'x86_64-w64-mingw32'; Name = 'elish_d3d11umd_x64'; Def = 'elish_d3d11umd_x64.def'; ExtraLd = '' },
    @{ Arch = 'x86'; Prefix = 'i686-w64-mingw32'; Name = 'elish_d3d11umd_x86'; Def = 'elish_d3d11umd_x86.def'; ExtraLd = '-Wl,--kill-at' }
)
if ($OnlyDxvkDll -ne 'All') {
    if (-not $BuildDxvk -or $BuildTurnip) {
        throw '-OnlyDxvkDll requires -Components DXVK (it cannot be combined with Turnip/All).'
    }
    if ($Force) {
        throw '-OnlyDxvkDll cannot be combined with -Force; this mode preserves every unselected DXVK cache and package file.'
    }
    $selectedDxvkBuilds = @($allDxvkBuilds | Where-Object { ($_.Name + '.dll') -ieq $OnlyDxvkDll })
    if ($selectedDxvkBuilds.Count -ne 1) { throw "Unsupported DXVK DLL target: $OnlyDxvkDll" }
}
else {
    $selectedDxvkBuilds = @($allDxvkBuilds)
}
if ($ForceMesaSource -and -not $BuildTurnip) {
    throw '-ForceMesaSource requires -Components Turnip or All.'
}

function Resolve-CommandPath([string]$Name) {
    $cmd = Get-Command -Name $Name -ErrorAction Stop | Select-Object -First 1
    if ($cmd.Source) { return $cmd.Source }
    if ($cmd.Path) { return $cmd.Path }
    throw "Cannot resolve executable path for '$Name'."
}

function Invoke-External {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [Parameter(Mandatory = $true)][string[]]$ArgumentList,
        [Parameter(Mandatory = $true)][string]$Label,
        [string]$WorkingDirectory = ''
    )
    $oldLocation = Get-Location
    try {
        if ($WorkingDirectory) { Set-Location -LiteralPath $WorkingDirectory }
        Write-Host ("[RUN] {0}" -f $Label) -ForegroundColor DarkCyan
        & $FilePath @ArgumentList
        $exitCode = $LASTEXITCODE
    }
    finally {
        Set-Location -LiteralPath $oldLocation.Path
    }
    if ($null -eq $exitCode -or $exitCode -ne 0) {
        throw "$Label failed (exit code $exitCode)."
    }
}

function ConvertTo-MesonLiteral([string]$Value) {
    $s = $Value.Replace('\', '/').Replace("'", "\'")
    return "'$s'"
}

function Copy-OverlayTree([string]$Source, [string]$Destination, [string]$ManifestPath) {
    if (-not (Test-Path -LiteralPath $Source -PathType Container)) {
        throw "Elish Mesa overlay not found: $Source"
    }

    $sourceRoot = [IO.Path]::GetFullPath($Source).TrimEnd('\')
    $destinationRoot = [IO.Path]::GetFullPath($Destination)
    $currentFiles = @(Get-ChildItem -LiteralPath $sourceRoot -File -Recurse | ForEach-Object {
        $_.FullName.Substring($sourceRoot.Length).TrimStart([char[]]@('\', '/')).Replace('\', '/')
    } | Sort-Object -Unique)

    # Remove only files that belonged to the previous overlay but no longer exist
    # in the current overlay. Never clean or recreate the upstream Mesa source tree.
    if (Test-Path -LiteralPath $ManifestPath -PathType Leaf) {
        foreach ($oldRelative in @(Get-Content -LiteralPath $ManifestPath -ErrorAction Stop)) {
            $oldRelative = $oldRelative.Trim()
            if (-not $oldRelative -or $oldRelative -in $currentFiles) { continue }
            $oldPath = [IO.Path]::GetFullPath((Join-Path $destinationRoot ($oldRelative.Replace('/', [string][IO.Path]::DirectorySeparatorChar))))
            $destinationPrefix = $destinationRoot.TrimEnd('\') + [IO.Path]::DirectorySeparatorChar
            if (-not $oldPath.StartsWith($destinationPrefix, [StringComparison]::OrdinalIgnoreCase)) {
                throw "Invalid path in Elish overlay manifest: $oldRelative"
            }
            if (Test-Path -LiteralPath $oldPath -PathType Leaf) {
                Remove-Item -LiteralPath $oldPath -Force
            }
        }
    }

    foreach ($relative in $currentFiles) {
        $sourceFile = Join-Path $sourceRoot ($relative.Replace('/', [string][IO.Path]::DirectorySeparatorChar))
        $target = Join-Path $destinationRoot ($relative.Replace('/', [string][IO.Path]::DirectorySeparatorChar))
        New-Item -ItemType Directory -Path (Split-Path -Parent $target) -Force | Out-Null
        Copy-Item -LiteralPath $sourceFile -Destination $target -Force
    }
    [IO.File]::WriteAllLines($ManifestPath, $currentFiles, [Text.UTF8Encoding]::new($false))
}

function Find-WdkHeader([string]$Root, [string]$Name) {
    $preferred = @(
        (Join-Path $Root "um\$Name"),
        (Join-Path $Root "shared\$Name"),
        (Join-Path $Root "km\$Name")
    )
    foreach ($path in $preferred) {
        if (Test-Path -LiteralPath $path -PathType Leaf) { return (Get-Item -LiteralPath $path).FullName }
    }
    $found = Get-ChildItem -LiteralPath $Root -Recurse -File -Filter $Name -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($found) { return $found.FullName }
    throw "Required WDK header '$Name' was not found under '$Root'. Install the Windows Driver Kit user-mode headers."
}

function Write-MesonCrossFile {
    param(
        [string]$Path,
        [string]$LlvmDirectory,
        [string]$WdkDirectory,
        [string]$CpuFamily,
        [string]$Cpu,
        [string]$Prefix
    )
    $wdkUm = ConvertTo-MesonLiteral (Join-Path $WdkDirectory 'um')
    $wdkShared = ConvertTo-MesonLiteral (Join-Path $WdkDirectory 'shared')
    $wdkKm = ConvertTo-MesonLiteral (Join-Path $WdkDirectory 'km')
    $c = ConvertTo-MesonLiteral (Join-Path $LlvmDirectory ($Prefix + '-clang.exe'))
    $cpp = ConvertTo-MesonLiteral (Join-Path $LlvmDirectory ($Prefix + '-clang++.exe'))
    $windres = ConvertTo-MesonLiteral (Join-Path $LlvmDirectory ($Prefix + '-windres.exe'))
    $ar = ConvertTo-MesonLiteral (Join-Path $LlvmDirectory 'llvm-ar.exe')
    $strip = ConvertTo-MesonLiteral (Join-Path $LlvmDirectory 'llvm-strip.exe')
    $lines = @(
        '[binaries]',
        "c = $c",
        "cpp = $cpp",
        "ar = $ar",
        "strip = $strip",
        "windres = $windres",
        '',
        '[built-in options]',
        "c_link_args = ['-static']",
        "cpp_link_args = ['-static']",
        "c_args = ['-idirafter', $wdkUm, '-idirafter', $wdkShared, '-idirafter', $wdkKm]",
        "cpp_args = ['-idirafter', $wdkUm, '-idirafter', $wdkShared, '-idirafter', $wdkKm]",
        '',
        '[host_machine]',
        "system = 'windows'",
        "cpu_family = '$CpuFamily'",
        "cpu = '$Cpu'",
        "endian = 'little'",
        '',
        '[properties]',
        'needs_exe_wrapper = true',
        ''
    )
    [IO.File]::WriteAllLines($Path, $lines, [Text.Encoding]::ASCII)
}

function Build-TurnipArchitecture {
    param([string]$Architecture, [string]$CrossFileName, [string]$Target)
    $buildDirectory = Join-Path $mesaDirectory ("build-turnip-" + $Architecture)
    $crossFile = Join-Path $crossDirectory $CrossFileName
    $mesonCoreData = Join-Path $buildDirectory 'meson-private\coredata.dat'
    $mesonBuildNinja = Join-Path $buildDirectory 'build.ninja'
    $hasValidMesonState = (Test-Path -LiteralPath $mesonCoreData -PathType Leaf) -and
                          (Test-Path -LiteralPath $mesonBuildNinja -PathType Leaf)
    $setupArgs = @('setup')
    if (Test-Path -LiteralPath $buildDirectory) {
        if ($hasValidMesonState) {
            $setupArgs += @('--reconfigure', $buildDirectory)
        }
        else {
            Write-Warning "Existing Turnip build directory is not a valid Meson build tree; replacing it: $buildDirectory"
            Remove-Item -LiteralPath $buildDirectory -Recurse -Force
            $setupArgs += @($buildDirectory, $mesaSource)
        }
    }
    else {
        $setupArgs += @($buildDirectory, $mesaSource)
    }
    $setupArgs += @(
        '--cross-file', $crossFile,
        '--buildtype=release', '--strip',
        '-Dplatforms=windows', '-Dglx=disabled', '-Degl=disabled', '-Dgbm=disabled',
        '-Dopengl=false', '-Dgles1=disabled', '-Dgles2=disabled',
        '-Dgallium-drivers=', '-Dvulkan-drivers=freedreno',
        '-Dfreedreno-kmds=wddm', '-Dllvm=disabled', '-Dshared-glapi=disabled',
        '-Dbuild-tests=false', '-Dzlib:default_library=static'
    )
    Invoke-External -FilePath $mesonExe -ArgumentList $setupArgs -Label "Meson configure Turnip $Architecture"
    Invoke-External -FilePath $ninjaExe -ArgumentList @('-C', $buildDirectory, "-j$Jobs", $Target) -Label "Build Turnip ICD $Architecture"
    $output = Join-Path $buildDirectory ($Target -replace '/', '\')
    if (-not (Test-Path -LiteralPath $output -PathType Leaf) -or (Get-Item -LiteralPath $output).Length -eq 0) {
        throw "Turnip output missing or empty: $output"
    }
}

# Require a Windows PowerShell host. This script intentionally does not have a WSL/Linux path.
if ([Environment]::OSVersion.Platform -ne [PlatformID]::Win32NT) {
    throw 'build-mesa.ps1 must run in Windows PowerShell 5.1+ or PowerShell 7+ on Windows. WSL/Linux is not supported.'
}
if ($PSVersionTable.PSVersion -lt [version]'5.1') {
    throw 'PowerShell 5.1 or newer is required.'
}
if (-not [Environment]::Is64BitOperatingSystem -or -not [Environment]::Is64BitProcess) {
    throw 'Run this build from a 64-bit PowerShell process on 64-bit Windows.'
}

# Resolve the project and output paths.
$gpuRoot = (Resolve-Path -LiteralPath $PSScriptRoot).Path
$repoRoot = Split-Path -Parent (Split-Path -Parent $gpuRoot)
$mesaDirectory = Join-Path $gpuRoot 'mesa'
$mesaSource = Join-Path $mesaDirectory 'mesa-26.2.7'
$mesaOverlay = Join-Path $mesaDirectory 'umd-mesa-26.2.7'
$dxvkUmd = Join-Path $gpuRoot 'umd-dxvk'
$dxvkSource = Join-Path $mesaDirectory 'dxvk-umd'
$crossDirectory = Join-Path $mesaDirectory 'crossfiles'
$hostTools = Join-Path $mesaDirectory 'host-tools'

if ([string]::IsNullOrWhiteSpace($OutputDirectory)) {
    $OutputDirectory = Join-Path $repoRoot 'Platform\Drivers\16_elish-rgpu'
}
New-Item -ItemType Directory -Path $OutputDirectory, $mesaDirectory, $crossDirectory, $hostTools -Force | Out-Null
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)

# Discover native Windows toolchain executables. Add both the base Python directory and
# sysconfig's Scripts directory before resolving meson.exe/ninja.exe (pip --user installs
# place these launchers under the per-user Scripts directory, which is often not on PATH).
try {
    $pythonPath = Resolve-CommandPath $PythonExe
    $pythonProbe = (& $pythonPath -c "import sys; print(sys.executable)").Trim()
    if ($LASTEXITCODE -ne 0 -or -not $pythonProbe) { throw "'$pythonPath' is not a working Python interpreter." }
    $pythonPath = $pythonProbe
}
catch {
    if ($PythonExe -ne 'python.exe') { throw }
    $pyLauncher = Resolve-CommandPath 'py.exe'
    $pythonPath = (& $pyLauncher -3 -c "import sys; print(sys.executable)").Trim()
    if ($LASTEXITCODE -ne 0 -or -not $pythonPath -or -not (Test-Path -LiteralPath $pythonPath -PathType Leaf)) {
        throw 'Python 3 was not found. Install Python 3.11+ x64 or pass -PythonExe with the full python.exe path.'
    }
}
$pythonDirectory = Split-Path -Parent $pythonPath
$pythonScriptsOutput = @(& $pythonPath -c "import os, site, sysconfig; p=[sysconfig.get_path('scripts'), os.path.join(site.getuserbase(), 'Scripts')]; p += [sysconfig.get_path('scripts', scheme='nt_user')] if 'nt_user' in sysconfig.get_scheme_names() else []; print('\n'.join(dict.fromkeys(os.path.abspath(x) for x in p if x)))")
if ($LASTEXITCODE -ne 0 -or $pythonScriptsOutput.Count -eq 0) {
    throw "Unable to determine the Python Scripts directories using '$pythonPath'."
}
$pythonScriptsDirs = @($pythonScriptsOutput | ForEach-Object { $_.Trim() } | Where-Object { $_ } | Select-Object -Unique)
$env:PATH = "$pythonDirectory;$($pythonScriptsDirs -join ';');$env:PATH"
$mesonExe = $null
$ninjaExe = $null
$gitExe = $null
if ($BuildTurnip) {
    $mesonExe = Resolve-CommandPath 'meson.exe'
    $ninjaExe = Resolve-CommandPath 'ninja.exe'
}
if ($BuildDxvk) {
    $gitExe = Resolve-CommandPath 'git.exe'
}

# IMPORTANT: Prefer the Windows inbox bsdtar (C:\Windows\System32\tar.exe).
# MSYS2 ships GNU tar at usr\bin\tar.exe which treats "D:" in "-C D:\..." as a
# remote host and fails with "Cannot connect to D: resolve failed". Resolve-
# CommandPath is unsafe here because MSYS2 or user PATH entries may shadow it.
$windowsTarExe = Join-Path $env:SystemRoot 'System32\tar.exe'
# The tar path is resolved once, but existence is required only when the Mesa
# source tree is absent and an actual extraction is necessary.
$tarExe = $windowsTarExe

$pythonVersionText = (& $pythonPath -c "import sys; print('%d.%d' % sys.version_info[:2])").Trim()
if ($LASTEXITCODE -ne 0) { throw "Unable to query Python version from '$pythonPath'." }
try { $pythonVersion = [version]$pythonVersionText } catch { throw "Unexpected Python version response: '$pythonVersionText'." }
if ($pythonVersion -lt [version]'3.11') {
    throw "Python 3.11 or newer is required; found '$pythonVersionText' at '$pythonPath'."
}
if ($BuildTurnip) {
    & $pythonPath -c "import mako, yaml, packaging, ply, mesonbuild"
    if ($LASTEXITCODE -ne 0) {
        throw 'Required Turnip Python packages are missing. Run: py -3 -m pip install --upgrade meson ninja mako pyyaml packaging ply'
    }
}

$llvmBinSource = if ($PSBoundParameters.ContainsKey('LlvmBin')) {
    '-LlvmBin command-line parameter'
} elseif (-not [string]::IsNullOrWhiteSpace($env:ELISH_LLVM_MINGW_BIN)) {
    'ELISH_LLVM_MINGW_BIN environment variable'
} else {
    'default D:\Tools\llvm-mingw\bin'
}
if ([string]::IsNullOrWhiteSpace($LlvmBin) -or (Split-Path -Path $LlvmBin -Leaf) -match '^-') {
    throw "Invalid llvm-mingw path '$LlvmBin' (source: $llvmBinSource). A command-line switch appears to have been passed as a directory. Check PowerShell parameter forwarding; do not change PATH to work around this error."
}
$llvmBin = [IO.Path]::GetFullPath($LlvmBin)
$glslangSource = [IO.Path]::GetFullPath($GlslangExe)
$glslangDirectory = Split-Path -Parent $glslangSource
$msysRoot = [IO.Path]::GetFullPath($Msys2Root)
$msysUsrBin = Join-Path $msysRoot 'usr\bin'
$makeExe = Join-Path $msysUsrBin 'make.exe'
$cygpathExe = Join-Path $msysUsrBin 'cygpath.exe'

if (-not (Test-Path -LiteralPath $llvmBin -PathType Container)) { throw "llvm-mingw bin directory not found: $llvmBin. Install the Windows x86_64 host release and pass -LlvmBin." }
if (-not (Test-Path -LiteralPath $glslangSource -PathType Leaf)) { throw "glslangValidator.exe not found: $glslangSource. Install the Windows glslang binary and pass -GlslangExe." }
$requiredLlvmTools = @('llvm-ar.exe', 'llvm-strip.exe')
$requiredCompilerPrefixes = @()
if ($BuildTurnip) {
    $requiredCompilerPrefixes += @('aarch64-w64-mingw32', 'x86_64-w64-mingw32', 'i686-w64-mingw32')
}
if ($BuildDxvk) {
    $requiredCompilerPrefixes += @($selectedDxvkBuilds | ForEach-Object { $_.Prefix })
}
foreach ($prefix in @($requiredCompilerPrefixes | Select-Object -Unique)) {
    $requiredLlvmTools += @("$prefix-clang.exe", "$prefix-clang++.exe", "$prefix-windres.exe")
}
foreach ($required in @($requiredLlvmTools | Select-Object -Unique)) {
    if (-not (Test-Path -LiteralPath (Join-Path $llvmBin $required) -PathType Leaf)) { throw "Required llvm-mingw tool missing: $(Join-Path $llvmBin $required)" }
}
$requiredMsysTools = @()
if ($BuildTurnip) { $requiredMsysTools += @('awk.exe', 'sed.exe', 'head.exe', 'cp.exe', 'mkdir.exe', 'rm.exe') }
if ($BuildDxvk) { $requiredMsysTools += @('make.exe', 'sh.exe', 'cygpath.exe', 'head.exe', 'cp.exe', 'mkdir.exe', 'rm.exe') }
foreach ($required in @($requiredMsysTools | Select-Object -Unique)) {
    if (-not (Test-Path -LiteralPath (Join-Path $msysUsrBin $required) -PathType Leaf)) {
        throw "MSYS2 native Windows tool missing: $(Join-Path $msysUsrBin $required). For Turnip install gawk/sed/coreutils; for DXVK install make/bash/coreutils."
    }
}

$wdkVersion = Get-ChildItem -LiteralPath $WdkIncludeRoot -Directory -ErrorAction Stop |
    Where-Object { $_.Name -match '^10\.0\.' } |
    Sort-Object { [version]$_.Name } -Descending |
    Where-Object {
        (Test-Path -LiteralPath (Join-Path $_.FullName 'um')) -and
        (Test-Path -LiteralPath (Join-Path $_.FullName 'shared')) -and
        (Test-Path -LiteralPath (Join-Path $_.FullName 'km'))
    } | Select-Object -First 1
if (-not $wdkVersion) { throw "WDK Include version with um/shared/km was not found under '$WdkIncludeRoot'. Install Windows 11 WDK." }
$wdkInclude = $wdkVersion.FullName
foreach ($header in @('d3dkmthk.h', 'd3dkmdt.h', 'd3dukmdt.h')) { [void](Find-WdkHeader $wdkInclude $header) }

# Make all Windows-native tools available to Meson/Ninja and the MSYS2 make process.
$env:PATH = "$llvmBin;$msysUsrBin;$hostTools;$glslangDirectory;$pythonDirectory;$($pythonScriptsDirs -join ';');$env:PATH"
$env:PYTHONUTF8 = '1'
$env:PYTHONIOENCODING = 'utf-8'
$env:GIT_CONFIG_COUNT = '0'
$env:MSYSTEM = 'MSYS'
$env:MSYS2_PATH_TYPE = 'inherit'
if ($BuildDxvk) { $env:SHELL = '/usr/bin/sh.exe' }
$env:CCACHE_DISABLE = '1'
if ($Jobs -le 0) {
    $Jobs = [Math]::Max(1, [Environment]::ProcessorCount)
}

Write-Host ("=== Elish GPU: Windows-native build components: {0} ===" -f ($componentSelection -join ', ')) -ForegroundColor Cyan
Write-Host "Windows host       : $([Environment]::OSVersion.VersionString)"
Write-Host "Python             : $pythonPath"
if ($BuildTurnip) { Write-Host "Meson              : $mesonExe"; Write-Host "Ninja              : $ninjaExe" }
Write-Host "llvm-mingw         : $llvmBin (source: $llvmBinSource)"
Write-Host "glslangValidator   : $glslangSource"
Write-Host "Windows tar (first extraction only): $tarExe"
if ($BuildDxvk) { Write-Host "MSYS2 GNU Make     : $makeExe (native Windows executable; no WSL)" }
Write-Host "WDK headers        : $($wdkVersion.Name)"
Write-Host "Parallel jobs      : $Jobs"
Write-Host "Output             : $OutputDirectory"

# Copy/rename glslang to a predictable native Windows path used by Meson and GNU Make.
$glslangStaged = Join-Path $hostTools 'glslangValidator.exe'
if (-not ([IO.Path]::GetFullPath($glslangSource).Equals([IO.Path]::GetFullPath($glslangStaged), [StringComparison]::OrdinalIgnoreCase))) {
    Copy-Item -LiteralPath $glslangSource -Destination $glslangStaged -Force
}

# Heavy/one-time regression checks are not part of every normal build.
# Run them only when explicitly requested with -RunHostTests.
if ($RunHostTests) {
    $hostTestScript = Join-Path $gpuRoot 'scripts\test_gpu_host.ps1'
    Write-Host '[RUN] Elish GPU Windows host regression tests (explicit opt-in)' -ForegroundColor DarkCyan
    & $hostTestScript -LlvmBin $llvmBin -PythonExe $pythonPath
    if (-not $?) { throw 'Elish GPU Windows host regression tests failed.' }
}

# In component mode, invalidate only artifacts that are about to be rebuilt.
# A failed DXVK-only build must not erase the already-built Turnip ICDs, and vice versa.
$turnipPayload = @(
    'system32\vulkan_freedreno.dll', 'system32\vulkan_freedreno_x64.dll', 'syswow64\vulkan_freedreno_x86.dll',
    'system32\freedreno_icd.aarch64.json', 'system32\freedreno_icd.x64.json', 'syswow64\freedreno_icd.x86.json'
)
$dxvkPayload = @(
    'system32\elish_d3d11umd.dll', 'system32\elish_d3d11umd_x64.dll', 'syswow64\elish_d3d11umd_x86.dll'
)
if ($BuildTurnip) {
    foreach ($relative in $turnipPayload) { Remove-Item -LiteralPath (Join-Path $OutputDirectory $relative) -Force -ErrorAction SilentlyContinue }
}
if ($BuildDxvk -and $OnlyDxvkDll -eq 'All') {
    foreach ($relative in $dxvkPayload) { Remove-Item -LiteralPath (Join-Path $OutputDirectory $relative) -Force -ErrorAction SilentlyContinue }
}
# A single-DLL update deliberately leaves the previous package copy in place until
# the new DLL has compiled and passed the non-empty output check. This is rollback-safe.

# The top-level build-all.ps1 enables this by default for an explicit -BuildMesa request.
# Only build directories for the requested components are removed; source trees and the
# other component's caches are left untouched.
if ($CleanBuildDirectories) {
    $cleanBuildPaths = @()
    if ($BuildTurnip) {
        $cleanBuildPaths += @(
            (Join-Path $mesaDirectory 'build-turnip-arm64'),
            (Join-Path $mesaDirectory 'build-turnip-x64'),
            (Join-Path $mesaDirectory 'build-turnip-x86')
        )
    }
    if ($BuildDxvk) {
        $cleanBuildPaths += @($selectedDxvkBuilds | ForEach-Object {
            Join-Path $mesaDirectory ("build-dxvk-" + $_.Arch)
        })
    }
    foreach ($cleanPath in $cleanBuildPaths) {
        if (Test-Path -LiteralPath $cleanPath) {
            Write-Host "[CLEAN] Remove selected build cache: $cleanPath" -ForegroundColor DarkYellow
            Remove-Item -LiteralPath $cleanPath -Recurse -Force
        }
    }
}

if ($Force -or $ForceMesaSource) {
    $forcePaths = @()
    $forceTurnip = $BuildTurnip -and ($Force -or $ForceMesaSource)
    $forceDxvk = $BuildDxvk -and $Force
    if ($forceTurnip) {
        $forcePaths += @(
            $mesaSource,
            (Join-Path $mesaDirectory 'build-turnip-arm64'),
            (Join-Path $mesaDirectory 'build-turnip-x64'),
            (Join-Path $mesaDirectory 'build-turnip-x86'),
            (Join-Path $mesaDirectory '.elish-mesa-overlay-manifest.txt')
        )
    }
    if ($forceDxvk) {
        $forcePaths += @(
            $dxvkSource,
            (Join-Path $mesaDirectory 'build-dxvk-arm64'),
            (Join-Path $mesaDirectory 'build-dxvk-x64'),
            (Join-Path $mesaDirectory 'build-dxvk-x86'),
            (Join-Path $mesaDirectory 'out')
        )
    }
    foreach ($path in $forcePaths) {
        if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Recurse -Force }
    }
}

if ($BuildTurnip) {
    # Reuse the Mesa source tree. Only download/extract when the source directory is absent.
    # The upstream source patch marker is checked before applying any one-time Windows fixes.
    $mesaBuildFile = Join-Path $mesaSource 'meson.build'
    if (Test-Path -LiteralPath $mesaBuildFile -PathType Leaf) {
        Write-Host "Mesa source already exists: $mesaSource (no extraction)" -ForegroundColor DarkGray
    }
    else {
        # A missing source tree is a fresh upstream checkout; discard only the old
        # overlay ownership list so it cannot remove unrelated upstream files.
        Remove-Item -LiteralPath (Join-Path $mesaDirectory '.elish-mesa-overlay-manifest.txt') -Force -ErrorAction SilentlyContinue
        if (-not (Test-Path -LiteralPath $windowsTarExe -PathType Leaf)) {
            throw "Windows inbox tar.exe was not found at '$windowsTarExe'. This build intentionally refuses PATH fallback so MSYS2 GNU tar cannot be selected accidentally. Repair/enable the Windows tar.exe component before the first Mesa extraction."
        }
        $archive = Join-Path $mesaDirectory 'mesa-26.2.7.tar.xz'
        if (-not (Test-Path -LiteralPath $archive -PathType Leaf) -or (Get-Item -LiteralPath $archive).Length -eq 0) {
            Write-Host "Downloading Mesa 26.2.7: $MesaArchiveUrl" -ForegroundColor Cyan
            $partial = "$archive.part"
            Remove-Item -LiteralPath $partial -Force -ErrorAction SilentlyContinue
            Invoke-WebRequest -Uri $MesaArchiveUrl -OutFile $partial -UseBasicParsing
            if (-not (Test-Path -LiteralPath $partial) -or (Get-Item -LiteralPath $partial).Length -lt 1MB) { throw 'Mesa source download appears incomplete.' }
            Move-Item -LiteralPath $partial -Destination $archive -Force
        }
        $extractDirectory = Join-Path $mesaDirectory ('.extract-' + [Guid]::NewGuid().ToString('N'))
        New-Item -ItemType Directory -Path $extractDirectory -Force | Out-Null
        try {
            Invoke-External -FilePath $tarExe -ArgumentList @('-xf', $archive, '-C', $extractDirectory) -Label 'Extract Mesa 26.2.7 source'
            $extractedRoot = Join-Path $extractDirectory 'mesa-26.2.7'
            if (-not (Test-Path -LiteralPath (Join-Path $extractedRoot 'meson.build'))) { throw "Mesa archive does not contain mesa-26.2.7/meson.build: $archive" }
            # Only remove a source directory that was proven incomplete (it had no meson.build).
            if (Test-Path -LiteralPath $mesaSource) { Remove-Item -LiteralPath $mesaSource -Recurse -Force }
            Move-Item -LiteralPath $extractedRoot -Destination $mesaSource
        }
        finally {
            Remove-Item -LiteralPath $extractDirectory -Recurse -Force -ErrorAction SilentlyContinue
        }
    }

    # This patchset is applied exactly once to the upstream Mesa source tree. It fixes
    # Windows glob() path separators in Freedreno's XML include checker and installs
    # the Elish WDDM Meson selector + C11 mutex adaptation. Later builds reuse the stamp.
    $mesaPatchMarker = Join-Path $mesaSource '.elish-source-patchset-v1'
    $mesaPatchMarkerValue = 'ELISH_MESA_26.2.7_SOURCE_PATCHSET=windows-paths+wddm-option+c11-mutex-v1'
    if (-not (Test-Path -LiteralPath $mesaPatchMarker -PathType Leaf) -or
        (Get-Content -LiteralPath $mesaPatchMarker -Raw).Trim() -ne $mesaPatchMarkerValue) {

        $versionFile = Join-Path $mesaSource 'VERSION'
        if (Test-Path -LiteralPath $versionFile -PathType Leaf) {
            $mesaVersion = (Get-Content -LiteralPath $versionFile -Raw).Trim()
            if ($mesaVersion -ne '26.2.7') { throw "Expected Mesa 26.2.7 source, found version '$mesaVersion' at $mesaSource" }
        }

        # Mesa's checker passes glob() results to an AWK allowlist that uses POSIX
        # paths. On Windows, glob() returns backslashes, so approved files are all
        # falsely rejected. Normalize the file list before invoking AWK.
        $xmlChecker = Join-Path $mesaSource 'src\freedreno\tests\check_xml_includes.py'
        if (-not (Test-Path -LiteralPath $xmlChecker -PathType Leaf)) { throw "Mesa Freedreno XML checker not found: $xmlChecker" }
        $xmlText = [IO.File]::ReadAllText($xmlChecker)
        $normalizer = 'files = [path.replace("\\", "/") for path in files]'
        if (-not $xmlText.Contains($normalizer)) {
            $xmlAnchor = 'result = subprocess.run('
            if (-not $xmlText.Contains($xmlAnchor)) { throw 'Mesa XML checker structure changed; cannot add Windows path normalization safely.' }
            $newline = if ($xmlText.Contains("`r`n")) { "`r`n" } else { "`n" }
            $insert = '# Windows glob() returns backslashes; the Freedreno AWK allowlist uses POSIX paths.' + $newline + $normalizer + $newline + $newline
            $xmlText = $xmlText.Replace($xmlAnchor, $insert + $xmlAnchor)
            [IO.File]::WriteAllText($xmlChecker, $xmlText, [Text.UTF8Encoding]::new($false))
        }

        # Mesa 26.2.7's option list needs the project-local WDDM KMD selector.
        $mesonOptions = Join-Path $mesaSource 'meson.options'
        if (-not (Test-Path -LiteralPath $mesonOptions)) { $mesonOptions = Join-Path $mesaSource 'meson_options.txt' }
        if (-not (Test-Path -LiteralPath $mesonOptions)) { throw 'Mesa meson.options/meson_options.txt was not found.' }
        $optionText = [IO.File]::ReadAllText($mesonOptions)
        $freedrenoOptionsAnchor = "choices : ['msm', 'kgsl', 'virtio', 'wsl']"
        if (-not $optionText.Contains("'wddm'")) {
            if (-not $optionText.Contains($freedrenoOptionsAnchor)) { throw 'Mesa freedreno-kmds choices changed; cannot safely add the Elish WDDM option.' }
            $optionText = $optionText.Replace($freedrenoOptionsAnchor, "choices : ['msm', 'kgsl', 'virtio', 'wsl', 'wddm']")
            [IO.File]::WriteAllText($mesonOptions, $optionText, [Text.UTF8Encoding]::new($false))
        }

        # C11 mtx_t is the declared pipeline_mutex type; use matching C11 lock functions on Windows.
        $tuShader = Join-Path $mesaSource 'src\freedreno\vulkan\tu_shader.cc'
        $tuShaderText = [IO.File]::ReadAllText($tuShader)
        if ($tuShaderText.Contains('pthread_mutex_lock(&dev->pipeline_mutex)')) {
            $tuShaderText = $tuShaderText.Replace('pthread_mutex_lock(&dev->pipeline_mutex)', 'mtx_lock(&dev->pipeline_mutex)')
        }
        if ($tuShaderText.Contains('pthread_mutex_unlock(&dev->pipeline_mutex)')) {
            $tuShaderText = $tuShaderText.Replace('pthread_mutex_unlock(&dev->pipeline_mutex)', 'mtx_unlock(&dev->pipeline_mutex)')
        }
        if (-not $tuShaderText.Contains('mtx_lock(&dev->pipeline_mutex)') -or -not $tuShaderText.Contains('mtx_unlock(&dev->pipeline_mutex)')) {
            throw 'Mesa tu_shader.cc pipeline_mutex locking API changed; review the C11 mutex adaptation before building.'
        }
        [IO.File]::WriteAllText($tuShader, $tuShaderText, [Text.UTF8Encoding]::new($false))

        [IO.File]::WriteAllText($mesaPatchMarker, $mesaPatchMarkerValue + "`r`n", [Text.UTF8Encoding]::new($false))
        Write-Host '[OK] Applied one-time Mesa source patchset and wrote patch marker.' -ForegroundColor Green
    }
    else {
        Write-Host '[SKIP] Mesa source patch marker already present; reusing patched Mesa source.' -ForegroundColor DarkGray
    }

    # Copy only files owned by the Elish overlay; remove obsolete previously-overlaid
    # files using the manifest, then overwrite the current overlay on every build.
    $overlayManifest = Join-Path $mesaDirectory '.elish-mesa-overlay-manifest.txt'
    Copy-OverlayTree -Source $mesaOverlay -Destination $mesaSource -ManifestPath $overlayManifest
    Invoke-External -FilePath $pythonPath -ArgumentList @((Join-Path $gpuRoot 'turnip-overlay\apply_elish_turnip_v2.py'), $mesaSource, $gpuRoot) -Label 'Apply Elish Turnip WDDM overlay'

    # Stage WDK public headers beside the Turnip WDDM backend; do not globally shadow MinGW windows.h.
    $wddmInclude = Join-Path $mesaSource 'src\freedreno\vulkan\wddm'
    New-Item -ItemType Directory -Path $wddmInclude -Force | Out-Null
    foreach ($header in @('d3dkmthk.h', 'd3dkmdt.h', 'd3dukmdt.h')) {
        Copy-Item -LiteralPath (Find-WdkHeader $wdkInclude $header) -Destination (Join-Path $wddmInclude $header) -Force
    }
    Remove-Item -LiteralPath (Join-Path $wddmInclude 'winapifamily.h') -Force -ErrorAction SilentlyContinue

    # Generate architecture-specific native Windows Meson cross files.
    Write-MesonCrossFile -Path (Join-Path $crossDirectory 'elish-arm64.ini') -LlvmDirectory $llvmBin -WdkDirectory $wdkInclude -CpuFamily 'aarch64' -Cpu 'armv8' -Prefix 'aarch64-w64-mingw32'
    Write-MesonCrossFile -Path (Join-Path $crossDirectory 'elish-x64.ini') -LlvmDirectory $llvmBin -WdkDirectory $wdkInclude -CpuFamily 'x86_64' -Cpu 'x86_64' -Prefix 'x86_64-w64-mingw32'
    Write-MesonCrossFile -Path (Join-Path $crossDirectory 'elish-x86.ini') -LlvmDirectory $llvmBin -WdkDirectory $wdkInclude -CpuFamily 'x86' -Cpu 'i686' -Prefix 'i686-w64-mingw32'

    # Build Mesa Turnip ICD for all supported process architectures.
    Build-TurnipArchitecture -Architecture 'arm64' -CrossFileName 'elish-arm64.ini' -Target 'src/freedreno/vulkan/vulkan_freedreno.dll'
    Build-TurnipArchitecture -Architecture 'x64' -CrossFileName 'elish-x64.ini' -Target 'src/freedreno/vulkan/vulkan_freedreno.dll'
    Build-TurnipArchitecture -Architecture 'x86' -CrossFileName 'elish-x86.ini' -Target 'src/freedreno/vulkan/vulkan_freedreno.dll'

}

if ($BuildDxvk) {
    # The upstream UMD branch stores dxbc-spirv, Vulkan/DirectX headers and
    # libdisplay-info as Git submodules. A shallow clone without --recurse-submodules
    # leaves those folders empty and makes the A650 patcher fail on dxbc_signature.h.
    if (-not (Test-Path -LiteralPath (Join-Path $dxvkSource '.git') -PathType Container)) {
        if (Test-Path -LiteralPath $dxvkSource) { Remove-Item -LiteralPath $dxvkSource -Recurse -Force }
        Invoke-External -FilePath $gitExe -ArgumentList @(
            'clone', '--depth', '1', '--recurse-submodules', '--shallow-submodules',
            '--branch', 'umd', 'https://github.com/anonymix007/dxvk.git', $dxvkSource
        ) -Label 'Clone DXVK UMD branch with recursive submodules'
    }
    else {
        Invoke-External -FilePath $gitExe -ArgumentList @('-C', $dxvkSource, 'fetch', '--depth', '1', 'origin', 'umd') -Label 'Fetch DXVK UMD branch'
        Invoke-External -FilePath $gitExe -ArgumentList @('-C', $dxvkSource, 'checkout', '--detach', '--force', 'FETCH_HEAD') -Label 'Reset DXVK UMD source to fetched branch'
        Invoke-External -FilePath $gitExe -ArgumentList @('-C', $dxvkSource, 'submodule', 'sync', '--recursive') -Label 'Synchronize DXVK submodule URLs'
        Invoke-External -FilePath $gitExe -ArgumentList @('-C', $dxvkSource, 'submodule', 'update', '--init', '--recursive', '--force', '--depth', '1') -Label 'Initialize/update DXVK recursive submodules'
    }

    # Check all submodules needed by the DXVK Makefile before applying any source patch.
    $requiredDxvkSubmodules = @(
        'include/native/directx', 'include/vulkan', 'include/spirv',
        'subprojects/libdisplay-info', 'subprojects/dxbc-spirv'
    )
    foreach ($relative in $requiredDxvkSubmodules) {
        $path = Join-Path $dxvkSource ($relative.Replace('/', [IO.Path]::DirectorySeparatorChar))
        if (-not (Test-Path -LiteralPath $path -PathType Container)) {
            throw "DXVK submodule '$relative' is not initialized at '$path'. Re-run build with Git for Windows network access; the script uses --recurse-submodules."
        }
    }
    $requiredDxvkPatchFiles = @(
        'src/d3d11/d3d11_video.cpp', 'src/d3d11/d3d11_texture.cpp',
        'subprojects/dxbc-spirv/dxbc/dxbc_signature.h',
        'subprojects/dxbc-spirv/ir/ir_utils.cpp',
        'subprojects/dxbc-spirv/ir/ir_utils.h'
    )
    foreach ($relative in $requiredDxvkPatchFiles) {
        $path = Join-Path $dxvkSource ($relative.Replace('/', [IO.Path]::DirectorySeparatorChar))
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
            throw "Required DXVK source file missing after recursive submodule update: $relative. Check Git submodule status and network access."
        }
    }
    $submoduleStatus = @(& $gitExe -C $dxvkSource submodule status --recursive)
    if ($LASTEXITCODE -ne 0) { throw 'Unable to query DXVK recursive submodule status.' }
    $uninitialized = @($submoduleStatus | Where-Object { $_ -match '^[+U-]' })
    if ($uninitialized.Count -gt 0) {
        throw "DXVK recursive submodule state does not match the pinned branch commits:`n$($uninitialized -join "`n")"
    }

    Invoke-External -FilePath $pythonPath -ArgumentList @((Join-Path $dxvkUmd 'apply_dxvk_a650_base.py'), $dxvkSource) -Label 'Apply Elish A650 DXVK base patch'
    Invoke-External -FilePath $pythonPath -ArgumentList @((Join-Path $dxvkUmd 'apply_dxvk_elish_a650.py'), $dxvkSource) -Label 'Apply Elish A650 compatibility patch'

    # GNU Make is used only for the upstream DXVK Makefile; MSYS2's tools are native Windows EXEs.
    $env:PATH = "$llvmBin;$msysUsrBin;$hostTools;$glslangDirectory;$pythonDirectory;$($pythonScriptsDirs -join ';');$env:PATH"
    $env:SHELL = '/usr/bin/sh.exe'
    $wdkIncludeMsys = (& $cygpathExe -u $wdkInclude).Trim()
    if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($wdkIncludeMsys)) { throw 'MSYS2 cygpath could not convert the WDK include directory.' }
    $makeUmd = Join-Path $dxvkUmd 'Makefile'
    if (-not (Test-Path -LiteralPath $makeUmd)) { throw "DXVK UMD Makefile missing: $makeUmd" }

    # f674 (2026-12-21): guard against a stale-object mix that silently changes a struct
    # layout.  The UMD Makefile must generate per-object .d files (-MMD -MP) so that a
    # header edit rebuilds exactly the objects that include it.  Without that, editing e.g.
    # thirdparty/triton/triton.h (TRITON_DEVICE is the first member of A650D11Device)
    # left the untouched objects on the old layout: the linked driver then had the
    # A650D11Device.retired_head list pointer at two different offsets and the driver
    # crashed in a650_reap_retired_vk with an access violation.  Two checks:
    #   1) the Makefile has to ask the compiler for dependency files;
    #   2) any object file that has no .d next to it comes from a build without
    #      dependency tracking and is removed, so it can never be linked in.
    $makeText = Get-Content -LiteralPath $makeUmd -Raw
    if ($makeText -notmatch '-MMD' -or $makeText -notmatch '-MP') {
        throw ("DXVK UMD Makefile has no header dependency tracking (-MMD -MP). " +
               "Refusing to build: a header change would silently mix object files with " +
               "different struct layouts.  See Sources/elish-rgpu/README.md (构建注意事项).")
    }
    foreach ($item in $selectedDxvkBuilds) {
        $objRoot = Join-Path $mesaDirectory ("build-dxvk-$($item.Arch)")
        if (Test-Path -LiteralPath $objRoot) {
            Get-ChildItem -LiteralPath $objRoot -Recurse -Filter '*.o' -File -ErrorAction SilentlyContinue |
                Where-Object { -not (Test-Path -LiteralPath ($_.FullName -replace '\.o$', '.d')) } |
                ForEach-Object {
                    Write-Host ("Removing object without dependency file (stale layout risk): " + $_.FullName)
                    Remove-Item -LiteralPath $_.FullName -Force
                }
        }
    }

    foreach ($item in $selectedDxvkBuilds) {
        $buildDirRelative = "../mesa/build-dxvk-$($item.Arch)"
        $makeArgs = @(
            "-j$Jobs",
            'SHELL=/usr/bin/sh.exe',
            "PREFIX=$($item.Prefix)",
            "BUILD_DIR=$buildDirRelative",
            'DXVK_PATH=../mesa/dxvk-umd',
            "WDK_INC=$wdkIncludeMsys",
            'GLSLANG=../mesa/host-tools/glslangValidator.exe',
            "PYTHON=$([IO.Path]::GetFileName($pythonPath))",
            "UMD_NAME=$($item.Name)",
            "DEF_FILE=$($item.Def)",
            "EXTRA_LDFLAGS=$($item.ExtraLd)"
        )
        Invoke-External -FilePath $makeExe -ArgumentList $makeArgs -Label "Build DXVK D3D11 UMD $($item.Arch)" -WorkingDirectory $dxvkUmd
        $dll = Join-Path (Join-Path $mesaDirectory ("build-dxvk-$($item.Arch)\dist")) ($item.Name + '.dll')
        if (-not (Test-Path -LiteralPath $dll -PathType Leaf) -or (Get-Item -LiteralPath $dll).Length -eq 0) { throw "DXVK UMD output missing or empty: $dll" }
        $archOut = Join-Path (Join-Path $mesaDirectory 'out') $item.Arch
        New-Item -ItemType Directory -Path $archOut -Force | Out-Null
        Copy-Item -LiteralPath $dll -Destination (Join-Path $archOut ($item.Name + '.dll')) -Force
    }
}

# Stage only the selected component. Artifacts belonging to the other component stay intact.
$system32 = Join-Path $OutputDirectory 'system32'
$syswow64 = Join-Path $OutputDirectory 'syswow64'
New-Item -ItemType Directory -Path $system32, $syswow64 -Force | Out-Null

if ($BuildTurnip) {
    $turnipArtifacts = @(
        @{ Source = (Join-Path $mesaDirectory 'build-turnip-arm64\src\freedreno\vulkan\vulkan_freedreno.dll'); Destination = (Join-Path $system32 'vulkan_freedreno.dll') },
        @{ Source = (Join-Path $mesaDirectory 'build-turnip-x64\src\freedreno\vulkan\vulkan_freedreno.dll'); Destination = (Join-Path $system32 'vulkan_freedreno_x64.dll') },
        @{ Source = (Join-Path $mesaDirectory 'build-turnip-x86\src\freedreno\vulkan\vulkan_freedreno.dll'); Destination = (Join-Path $syswow64 'vulkan_freedreno_x86.dll') }
    )
    foreach ($artifact in $turnipArtifacts) {
        if (-not (Test-Path -LiteralPath $artifact.Source -PathType Leaf) -or (Get-Item -LiteralPath $artifact.Source).Length -eq 0) { throw "Required Turnip build output missing: $($artifact.Source)" }
        Copy-Item -LiteralPath $artifact.Source -Destination $artifact.Destination -Force
    }
    $icdArm64 = '{"file_format_version":"1.0.0","ICD":{"library_arch":"64","library_path":".\\vulkan_freedreno.dll","api_version":"1.3.0"}}'
    $icdX64 = '{"file_format_version":"1.0.0","ICD":{"library_arch":"64","library_path":".\\vulkan_freedreno_x64.dll","api_version":"1.3.0"}}'
    $icdX86 = '{"file_format_version":"1.0.0","ICD":{"library_arch":"32","library_path":".\\vulkan_freedreno_x86.dll","api_version":"1.3.0"}}'
    [IO.File]::WriteAllText((Join-Path $system32 'freedreno_icd.aarch64.json'), $icdArm64, [Text.UTF8Encoding]::new($false))
    [IO.File]::WriteAllText((Join-Path $system32 'freedreno_icd.x64.json'), $icdX64, [Text.UTF8Encoding]::new($false))
    [IO.File]::WriteAllText((Join-Path $syswow64 'freedreno_icd.x86.json'), $icdX86, [Text.UTF8Encoding]::new($false))
}

if ($BuildDxvk) {
    $allDxvkArtifacts = @(
        @{ Arch = 'arm64'; Name = 'elish_d3d11umd.dll'; Source = (Join-Path $mesaDirectory 'out\arm64\elish_d3d11umd.dll'); Destination = (Join-Path $system32 'elish_d3d11umd.dll') },
        @{ Arch = 'x64'; Name = 'elish_d3d11umd_x64.dll'; Source = (Join-Path $mesaDirectory 'out\x64\elish_d3d11umd_x64.dll'); Destination = (Join-Path $system32 'elish_d3d11umd_x64.dll') },
        @{ Arch = 'x86'; Name = 'elish_d3d11umd_x86.dll'; Source = (Join-Path $mesaDirectory 'out\x86\elish_d3d11umd_x86.dll'); Destination = (Join-Path $syswow64 'elish_d3d11umd_x86.dll') }
    )
    $dxvkArtifactsToStage = if ($OnlyDxvkDll -eq 'All') { @($allDxvkArtifacts) } else { @($allDxvkArtifacts | Where-Object { $_.Name -ieq $OnlyDxvkDll }) }
    foreach ($artifact in $dxvkArtifactsToStage) {
        if (-not (Test-Path -LiteralPath $artifact.Source -PathType Leaf) -or (Get-Item -LiteralPath $artifact.Source).Length -eq 0) { throw "Required DXVK build output missing: $($artifact.Source)" }
        Copy-Item -LiteralPath $artifact.Source -Destination $artifact.Destination -Force
        Write-Host ("[STAGE] {0} -> {1}" -f $artifact.Name, $artifact.Destination) -ForegroundColor DarkGray
    }
}

# When only one component is rebuilt, reuse a complete cached build of the other
# component if its package copy is absent. This avoids unnecessary recompilation
# and only falls back to a partial package when no complete cache exists.
if (-not $BuildTurnip -and $OnlyDxvkDll -eq 'All') {
    $cachedTurnipArtifacts = @(
        @{ Source = (Join-Path $mesaDirectory 'build-turnip-arm64\src\freedreno\vulkan\vulkan_freedreno.dll'); Destination = (Join-Path $system32 'vulkan_freedreno.dll') },
        @{ Source = (Join-Path $mesaDirectory 'build-turnip-x64\src\freedreno\vulkan\vulkan_freedreno.dll'); Destination = (Join-Path $system32 'vulkan_freedreno_x64.dll') },
        @{ Source = (Join-Path $mesaDirectory 'build-turnip-x86\src\freedreno\vulkan\vulkan_freedreno.dll'); Destination = (Join-Path $syswow64 'vulkan_freedreno_x86.dll') }
    )
    $turnipCacheComplete = @($cachedTurnipArtifacts | Where-Object { -not (Test-Path -LiteralPath $_.Source -PathType Leaf) -or (Get-Item -LiteralPath $_.Source).Length -eq 0 }).Count -eq 0
    if ($turnipCacheComplete) {
        foreach ($artifact in $cachedTurnipArtifacts) {
            $destinationExists = Test-Path -LiteralPath $artifact.Destination -PathType Leaf
            if (-not $destinationExists) { Copy-Item -LiteralPath $artifact.Source -Destination $artifact.Destination -Force }
        }
        $icdArm64 = '{"file_format_version":"1.0.0","ICD":{"library_arch":"64","library_path":".\\vulkan_freedreno.dll","api_version":"1.3.0"}}'
        $icdX64 = '{"file_format_version":"1.0.0","ICD":{"library_arch":"64","library_path":".\\vulkan_freedreno_x64.dll","api_version":"1.3.0"}}'
        $icdX86 = '{"file_format_version":"1.0.0","ICD":{"library_arch":"32","library_path":".\\vulkan_freedreno_x86.dll","api_version":"1.3.0"}}'
        foreach ($entry in @(
            @{ Path = (Join-Path $system32 'freedreno_icd.aarch64.json'); Content = $icdArm64 },
            @{ Path = (Join-Path $system32 'freedreno_icd.x64.json'); Content = $icdX64 },
            @{ Path = (Join-Path $syswow64 'freedreno_icd.x86.json'); Content = $icdX86 }
        )) {
            if (-not (Test-Path -LiteralPath $entry.Path -PathType Leaf)) { [IO.File]::WriteAllText($entry.Path, $entry.Content, [Text.UTF8Encoding]::new($false)) }
        }
        Write-Host '[REUSE] Staged the existing three-architecture Turnip build cache; Turnip was not rebuilt.' -ForegroundColor DarkGray
    }
}

if (-not $BuildDxvk) {
    $cachedDxvkArtifacts = @(
        @{ Source = (Join-Path $mesaDirectory 'out\arm64\elish_d3d11umd.dll'); Destination = (Join-Path $system32 'elish_d3d11umd.dll') },
        @{ Source = (Join-Path $mesaDirectory 'out\x64\elish_d3d11umd_x64.dll'); Destination = (Join-Path $system32 'elish_d3d11umd_x64.dll') },
        @{ Source = (Join-Path $mesaDirectory 'out\x86\elish_d3d11umd_x86.dll'); Destination = (Join-Path $syswow64 'elish_d3d11umd_x86.dll') }
    )
    $dxvkCacheComplete = @($cachedDxvkArtifacts | Where-Object { -not (Test-Path -LiteralPath $_.Source -PathType Leaf) -or (Get-Item -LiteralPath $_.Source).Length -eq 0 }).Count -eq 0
    if ($dxvkCacheComplete) {
        foreach ($artifact in $cachedDxvkArtifacts) {
            if (-not (Test-Path -LiteralPath $artifact.Destination -PathType Leaf)) { Copy-Item -LiteralPath $artifact.Source -Destination $artifact.Destination -Force }
        }
        Write-Host '[REUSE] Staged the existing three-architecture DXVK build cache; DXVK was not rebuilt.' -ForegroundColor DarkGray
    }
}

# Normalize all packaged ICD manifests every invocation. This prevents stale x86 paths in
# an x64 manifest from surviving a selective build or a package copied from an older tree.
if ($OnlyDxvkDll -eq 'All') {
    $icdManifestSpecs = @(
        @{ Json = (Join-Path $system32 'freedreno_icd.aarch64.json'); DllDir = $system32; Dll = 'vulkan_freedreno.dll'; Arch = '64' },
        @{ Json = (Join-Path $system32 'freedreno_icd.x64.json'); DllDir = $system32; Dll = 'vulkan_freedreno_x64.dll'; Arch = '64' },
        @{ Json = (Join-Path $syswow64 'freedreno_icd.x86.json'); DllDir = $syswow64; Dll = 'vulkan_freedreno_x86.dll'; Arch = '32' }
    )
    foreach ($spec in $icdManifestSpecs) {
        $dllPath = Join-Path $spec.DllDir $spec.Dll
        if (Test-Path -LiteralPath $dllPath -PathType Leaf) {
            $manifest = [ordered]@{
                file_format_version = '1.0.0'
                ICD = [ordered]@{
                    library_arch = $spec.Arch
                    library_path = ".\$($spec.Dll)"
                    api_version = '1.3.0'
                }
            }
            $jsonText = $manifest | ConvertTo-Json -Depth 4 -Compress
            [IO.File]::WriteAllText($spec.Json, $jsonText, [Text.UTF8Encoding]::new($false))
            $parsed = Get-Content -LiteralPath $spec.Json -Raw | ConvertFrom-Json
            if ($parsed.ICD.library_path -ne ".\$($spec.Dll)" -or $parsed.ICD.library_arch -ne $spec.Arch) {
                throw "Generated Vulkan ICD manifest has an invalid architecture/library mapping: $($spec.Json)"
            }
        }
    }
}


# Preserve metadata for a component that was not rebuilt during a selective build.
$buildInfoDirectory = Join-Path $PSScriptRoot 'out\build-info'
New-Item -ItemType Directory -Path $buildInfoDirectory -Force | Out-Null
$buildInfoPath = Join-Path $buildInfoDirectory 'GPU_BUILD_INFO.txt'
$legacyBuildInfoPath = Join-Path $OutputDirectory 'GPU_BUILD_INFO.txt'
# One-time migration: keep continuity from prior builds but stop shipping metadata in DriverStore.
if (-not (Test-Path -LiteralPath $buildInfoPath -PathType Leaf) -and (Test-Path -LiteralPath $legacyBuildInfoPath -PathType Leaf)) {
    Copy-Item -LiteralPath $legacyBuildInfoPath -Destination $buildInfoPath -Force
}
$previousInfo = @{}
if (Test-Path -LiteralPath $buildInfoPath -PathType Leaf) {
    foreach ($line in Get-Content -LiteralPath $buildInfoPath) {
        $separator = $line.IndexOf(':')
        if ($separator -gt 0) { $previousInfo[$line.Substring(0, $separator).Trim()] = $line.Substring($separator + 1).Trim() }
    }
}
$dxvkCommit = $previousInfo['DXVK commit']
if ($BuildDxvk) {
    $dxvkCommit = (& $gitExe -C $dxvkSource rev-parse HEAD).Trim()
    if ($LASTEXITCODE -ne 0 -or -not $dxvkCommit) { throw 'Unable to determine the DXVK UMD commit.' }
}
$now = [DateTime]::Now.ToString('yyyy-MM-ddTHH:mm:ssK')
$turnipBuildTime = $previousInfo['Turnip last built']
$dxvkBuildTime = $previousInfo['DXVK last built']
if ($BuildTurnip) { $turnipBuildTime = $now }
if ($BuildDxvk) { $dxvkBuildTime = $now }
$buildInfo = @(
    'GPU stack: Elish Adreno 650 DXVK D3D11 + Mesa Turnip',
    'Host build: Windows native PowerShell / Meson / Ninja / MSYS2 GNU Make',
    "glslang directory: $glslangDirectory",
    'WSL dependency: none',
    'Mesa: 26.2.7',
    'Mesa source patchset: windows-paths+wddm-option+c11-mutex-v1',
    'DXVK repository: https://github.com/anonymix007/dxvk.git',
    'DXVK branch: umd',
    "DXVK commit: $dxvkCommit",
    "Turnip last built: $turnipBuildTime",
    "DXVK last built: $dxvkBuildTime",
    "Last invocation components: $($componentSelection -join ', ')",
    "Last DXVK DLL selection: $OnlyDxvkDll",
    'KMD protocol: 2.0.2 (Elish A650; GMEM/UBWC opt-in)',
    'Target architectures: ARM64, x64, x86',
    "llvm-mingw bin: $llvmBin",
    "WDK headers: $($wdkVersion.Name)",
    "Build time local: $now"
)
[IO.File]::WriteAllLines($buildInfoPath, $buildInfo, [Text.UTF8Encoding]::new($false))
Remove-Item -LiteralPath $legacyBuildInfoPath -Force -ErrorAction SilentlyContinue

# Remove obsolete D3D10/Zink package layout only during a full/component package build.
# A single-DLL refresh must not clean or rewrite unrelated package files.
if ($OnlyDxvkDll -eq 'All') {
    # Remove obsolete D3D10/Zink package layout so installation cannot pick stale DLLs.
    foreach ($legacy in @('runtime', 'umd', 'vk', 'vk64')) {
        $legacyPath = Join-Path $OutputDirectory $legacy
        if (Test-Path -LiteralPath $legacyPath) { Remove-Item -LiteralPath $legacyPath -Recurse -Force }
    }
    foreach ($legacy in @('elishumd.dll', 'elishumd_x64.dll', 'elish_icd.json', 'elish_icd_x64.json')) {
        Remove-Item -LiteralPath (Join-Path $OutputDirectory $legacy) -Force -ErrorAction SilentlyContinue
    }
}

$requiredOutputs = @()
if ($BuildDxvk) {
    if ($OnlyDxvkDll -eq 'All') { $requiredOutputs += $dxvkPayload }
    else {
        $targetRelative = switch -CaseSensitive ($OnlyDxvkDll) {
            'elish_d3d11umd.dll' { 'system32\elish_d3d11umd.dll' }
            'elish_d3d11umd_x64.dll' { 'system32\elish_d3d11umd_x64.dll' }
            'elish_d3d11umd_x86.dll' { 'syswow64\elish_d3d11umd_x86.dll' }
        }
        $requiredOutputs += $targetRelative
    }
}
if ($BuildTurnip) { $requiredOutputs += $turnipPayload }
foreach ($relative in $requiredOutputs) {
    $full = Join-Path $OutputDirectory $relative
    if (-not (Test-Path -LiteralPath $full -PathType Leaf) -or (Get-Item -LiteralPath $full).Length -eq 0) { throw "GPU package output missing/empty: $full" }
}

if ($OnlyDxvkDll -ne 'All') {
    Write-Host ("Single-DLL build completed: {0}. Other DXVK DLLs, Turnip ICDs and KMD package files were reused unchanged." -f $OnlyDxvkDll) -ForegroundColor Green
}
else {
    Write-Host ("GPU component build completed: {0} (Windows native; WSL not used)." -f ($componentSelection -join ', ')) -ForegroundColor Green
}
Get-ChildItem -Path $system32, $syswow64 -File | Sort-Object FullName | ForEach-Object {
    '{0,-36} {1,12} bytes  SHA256={2}' -f $_.Name, $_.Length, (Get-FileHash $_.FullName -Algorithm SHA256).Hash
}
