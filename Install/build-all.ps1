param(
    [string]$CertName = "WDKTestCert Administrator",
    [string[]]$Only = @(),
    [switch]$BuildMesa,
    [ValidateSet('All', 'Turnip', 'DXVK')]
    [string[]]$MesaComponents = @('All'),
    [switch]$ForceMesaSource,
    [string]$LlvmBin = '',
    [ValidateSet('All', 'elish_d3d11umd.dll', 'elish_d3d11umd_x64.dll', 'elish_d3d11umd_x86.dll')]
    [string]$OnlyDxvkDll = 'All'
)

$ErrorActionPreference = "Stop"
$mesaComponentSelection = @($MesaComponents | Select-Object -Unique)
if ($mesaComponentSelection -contains 'All') { $mesaComponentSelection = @('All') }
if ($ForceMesaSource -and $mesaComponentSelection -notcontains 'All' -and $mesaComponentSelection -notcontains 'Turnip') {
    throw '-ForceMesaSource resets the Mesa Turnip source tree; include Turnip or use the default -MesaComponents All.'
}
$RepoRoot = Split-Path -Parent $PSScriptRoot

if ($OnlyDxvkDll -ne 'All') {
    if (-not $BuildMesa) { throw '-OnlyDxvkDll requires -BuildMesa.' }
    if ($mesaComponentSelection.Count -ne 1 -or $mesaComponentSelection[0] -ne 'DXVK') {
        throw '-OnlyDxvkDll requires -MesaComponents DXVK. Turnip must remain untouched.'
    }
    if ($ForceMesaSource) { throw '-OnlyDxvkDll cannot be combined with -ForceMesaSource.' }
    if ($Only.Count -gt 0 -and -not (@($Only | Where-Object { $_ -like '16_elish-rgpu' -or $_ -like 'elish-rgpu' }).Count -gt 0)) {
        throw '-OnlyDxvkDll can only target 16_elish-rgpu.'
    }

    $gpuSource = Join-Path $RepoRoot 'Sources\elish-rgpu'
    $gpuPackage = Join-Path $RepoRoot 'Platform\Drivers\16_elish-rgpu'
    $mesaBuildScript = Join-Path $gpuSource 'build-mesa.ps1'
    if (-not (Test-Path -LiteralPath $mesaBuildScript -PathType Leaf)) { throw "GPU build script not found: $mesaBuildScript" }
    New-Item -ItemType Directory -Path $gpuPackage -Force | Out-Null
    $singleDllBuildParams = @{
        OutputDirectory = $gpuPackage
        Components = [string[]]@('DXVK')
        OnlyDxvkDll = $OnlyDxvkDll
        CleanBuildDirectories = $true
    }
    if (-not [string]::IsNullOrWhiteSpace($LlvmBin)) { $singleDllBuildParams['LlvmBin'] = $LlvmBin }
    $targetRelative = switch ($OnlyDxvkDll) {
        'elish_d3d11umd.dll' { 'system32\elish_d3d11umd.dll' }
        'elish_d3d11umd_x64.dll' { 'system32\elish_d3d11umd_x64.dll' }
        'elish_d3d11umd_x86.dll' { 'syswow64\elish_d3d11umd_x86.dll' }
    }
    $targetPath = Join-Path $gpuPackage $targetRelative
    $gpuPackageRoot = [IO.Path]::GetFullPath($gpuPackage).TrimEnd([char[]]@('\', '/'))

    # Snapshot every packaged file except the selected target and non-driver build metadata.
    # The selected mode is intended to mutate exactly one packaged DLL and nothing else.
    $protectedBefore = @{}
    if (Test-Path -LiteralPath $gpuPackage -PathType Container) {
        foreach ($file in (Get-ChildItem -LiteralPath $gpuPackage -File -Recurse -Force)) {
            $relative = $file.FullName.Substring($gpuPackageRoot.Length).TrimStart([char[]]@('\', '/'))
            if ($relative -ieq $targetRelative -or $relative -ieq 'GPU_BUILD_INFO.txt') { continue }
            $protectedBefore[$relative] = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash
        }
    }

    Write-Host "=== UMD-only build: $OnlyDxvkDll ===" -ForegroundColor Cyan
    Write-Host 'KMD build/signing, INF/CAT generation and Turnip rebuild are explicitly skipped.' -ForegroundColor Yellow
    Write-Host "Only package output allowed to change: $targetRelative" -ForegroundColor DarkCyan
    & $mesaBuildScript @singleDllBuildParams
    if (-not $?) { throw "Single DXVK DLL build failed: $OnlyDxvkDll" }

    if (-not (Test-Path -LiteralPath $targetPath -PathType Leaf) -or (Get-Item -LiteralPath $targetPath).Length -eq 0) {
        throw "Single DXVK DLL output is missing or empty: $targetPath"
    }

    $protectedAfter = @{}
    foreach ($file in (Get-ChildItem -LiteralPath $gpuPackage -File -Recurse -Force)) {
        $relative = $file.FullName.Substring($gpuPackageRoot.Length).TrimStart([char[]]@('\', '/'))
        if ($relative -ieq $targetRelative -or $relative -ieq 'GPU_BUILD_INFO.txt') { continue }
        $protectedAfter[$relative] = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash
    }
    foreach ($relative in $protectedBefore.Keys) {
        if (-not $protectedAfter.ContainsKey($relative)) { throw "UMD-only build unexpectedly removed another package file: $relative" }
        if ($protectedAfter[$relative] -ne $protectedBefore[$relative]) { throw "UMD-only build unexpectedly modified another package file: $relative" }
    }
    foreach ($relative in $protectedAfter.Keys) {
        if (-not $protectedBefore.ContainsKey($relative)) { throw "UMD-only build unexpectedly added another package file: $relative" }
    }

    Write-Host ("[OK] {0} {1} bytes SHA256={2}" -f $targetPath, (Get-Item $targetPath).Length, (Get-FileHash $targetPath -Algorithm SHA256).Hash) -ForegroundColor Green
    Write-Host ("[REUSE] Verified {0} other package files remain byte-for-byte unchanged." -f $protectedAfter.Count) -ForegroundColor Green
    Write-Host 'KMD/SYS/INF/CAT were NOT rebuilt or modified. Install only this UMD with: .\Install\install-all.ps1 -OnlyD3D11Umd' -ForegroundColor Yellow
    return
}

# DriverVer uses Beijing local time. Its time is split across valid INF version fields:
# yy.MMdd.HHmm.ss (each version component must be less than 65535).
$BeijingZone    = [TimeZoneInfo]::FindSystemTimeZoneById("China Standard Time")
$BuildBeijing   = [TimeZoneInfo]::ConvertTimeFromUtc([DateTime]::UtcNow, $BeijingZone)
$BuildDate      = $BuildBeijing.ToString("MM/dd/yyyy", [Globalization.CultureInfo]::InvariantCulture)
$BuildVersion   = "{0}.{1}.{2}.{3}" -f $BuildBeijing.ToString("yy"), $BuildBeijing.ToString("MMdd"), $BuildBeijing.ToString("HHmm"), $BuildBeijing.ToString("ss")
$BuildDriverVer = "$BuildDate,$BuildVersion"
Write-Host "Build DriverVer (Beijing time): $BuildDriverVer" -ForegroundColor Cyan

function Set-InfDriverVer {
    param([Parameter(Mandatory = $true)][string]$Path)
    $bytes = [IO.File]::ReadAllBytes($Path)
    $encoding = [Text.Encoding]::Default
    if ($bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB -and $bytes[2] -eq 0xBF) {
        $encoding = [Text.UTF8Encoding]::new($true)
    } elseif ($bytes.Length -ge 2 -and $bytes[0] -eq 0xFF -and $bytes[1] -eq 0xFE) {
        $encoding = [Text.UnicodeEncoding]::new($false, $true)
    } elseif ($bytes.Length -ge 2 -and $bytes[0] -eq 0xFE -and $bytes[1] -eq 0xFF) {
        $encoding = [Text.UnicodeEncoding]::new($true, $true)
    }
    $text = [IO.File]::ReadAllText($Path, $encoding)
    if ($text -notmatch '(?im)^\s*DriverVer\s*=') { throw "DriverVer entry not found in $Path" }
    $text = [regex]::Replace($text, '(?im)^(\s*DriverVer\s*=\s*).*$', { param($m) $m.Groups[1].Value + $BuildDriverVer })
    [IO.File]::WriteAllText($Path, $text, $encoding)
}
$SourcesDir = Join-Path $RepoRoot "Sources"
$OutBase = Join-Path $RepoRoot "Platform\Drivers"

$Inf2Cat = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin\*\x86\inf2cat.exe" -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending | Select-Object -First 1 -ExpandProperty FullName
if (-not $Inf2Cat) { throw "inf2cat.exe not found under Windows Kits\10\bin" }

$InfVerif = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\Tools\*\x64\infverif.exe" -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending | Select-Object -First 1 -ExpandProperty FullName
if (-not $InfVerif) { throw "infverif.exe not found under Windows Kits\10\Tools" }

$MakeCat = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin\*\x86\makecat.exe" -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending | Select-Object -First 1 -ExpandProperty FullName
if (-not $MakeCat) {
    $MakeCat = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin\*\x64\makecat.exe" -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending | Select-Object -First 1 -ExpandProperty FullName
}
if (-not $MakeCat) { throw "makecat.exe not found under Windows Kits\10\bin" }

# Export signing certificate (or its root CA) to Platform\Drivers\ElishTestDriverCert.cer
New-Item -ItemType Directory -Path $OutBase -Force | Out-Null
$cert = Get-ChildItem Cert:\CurrentUser\My, Cert:\LocalMachine\My -ErrorAction SilentlyContinue |
    Where-Object { $_.Subject -like "*$CertName*" -or $_.FriendlyName -like "*$CertName*" } |
    Sort-Object NotAfter -Descending | Select-Object -First 1
if ($cert) {
    $chain = New-Object System.Security.Cryptography.X509Certificates.X509Chain
    $null = $chain.Build($cert)
    $exportCert = $cert
    if ($chain.ChainElements.Count -gt 1) {
        $exportCert = $chain.ChainElements[$chain.ChainElements.Count - 1].Certificate
    }
    $cerPath = Join-Path $OutBase "ElishTestDriverCert.cer"
    Export-Certificate -Cert $exportCert -FilePath $cerPath -Type CERT -Force | Out-Null
    Write-Host "Exported CA/Signing Cert -> $cerPath ($($exportCert.Subject))" -ForegroundColor Green
} else {
    throw "未在 CurrentUser\My 或 LocalMachine\My 中找到匹配 '$CertName' 的证书！"
}
$SignSha1 = $cert.Thumbprint

function Resign-KonaPackages {
    $konaRoot = Join-Path $RepoRoot 'Platform\Kona'
    $infFiles = @(Get-ChildItem -LiteralPath $konaRoot -Filter '*.inf' -File -Recurse -ErrorAction Stop)
    if ($infFiles.Count -eq 0) { throw "No Kona driver INF packages found under $konaRoot" }
    $packageDirs = $infFiles | Select-Object -ExpandProperty DirectoryName -Unique
    Write-Host ("=== Re-signing all Kona driver packages ({0}) ===" -f $packageDirs.Count) -ForegroundColor Cyan
    foreach ($packageDir in $packageDirs) {
        foreach ($inf in @(Get-ChildItem -LiteralPath $packageDir -Filter '*.inf' -File -Recurse)) {
            Set-InfDriverVer -Path $inf.FullName
        }
        $sysFiles = @(Get-ChildItem -LiteralPath $packageDir -Filter '*.sys' -File)
        if ($sysFiles.Count -eq 0) { throw "No SYS driver found beside Kona INF: $packageDir" }
        Write-Host "Re-signing Kona package: $packageDir" -ForegroundColor Yellow
        foreach ($sys in $sysFiles) {
            signtool sign /fd SHA256 /sha1 $SignSha1 $sys.FullName
            if ($LASTEXITCODE -ne 0) { throw "Failed to re-sign Kona driver: $($sys.FullName)" }
        }
        Get-ChildItem -LiteralPath $packageDir -Filter '*.cat' -File | Remove-Item -Force
        & $Inf2Cat /os:Server10_arm64 /driver:$packageDir
        if ($LASTEXITCODE -ne 0) { throw "Inf2Cat failed for Kona package: $packageDir" }
        $catalogs = @(Get-ChildItem -LiteralPath $packageDir -Filter '*.cat' -File)
        if ($catalogs.Count -eq 0) { throw "Inf2Cat produced no catalog for Kona package: $packageDir" }
        foreach ($catalog in $catalogs) {
            signtool sign /fd SHA256 /sha1 $SignSha1 $catalog.FullName
            if ($LASTEXITCODE -ne 0) { throw "Failed to sign Kona catalog: $($catalog.FullName)" }
        }
    }
    Write-Host ("Re-signed {0} Kona driver packages." -f $packageDirs.Count) -ForegroundColor Green
}

# Resign-KonaPackages

# Standalone output packages handled outside $Drivers; keep them during filtered builds.
$PreservedDirs = @("01_elish-pep", "03_WLAN_QCA6390")

# Ordered by install priority; 01_elish-pep and 03_WLAN_QCA6390 are handled separately.
$Drivers = @(
    @{ OutName = "02_elish-pwr";       Name = "elish-pwr";       Proj = "elishpwr.vcxproj";       Sys = "elishpwr.sys";       Infs = @("elishpwr.inf"); UseMakeCat = $false },
    @{ OutName = "04_elish-batt";      Name = "elish-batt";      Proj = "elishbatt.vcxproj";      Sys = "elishbatt.sys";      Infs = @("elishbatt.inf"); UseMakeCat = $false },
    @{ OutName = "05_elish-backlight"; Name = "elish-backlight"; Proj = "elishbl.vcxproj";        Sys = "elishbl.sys";        Infs = @("elishbl.inf"); UseMakeCat = $false },
    @{ OutName = "06_elish-touch";     Name = "elish-touch";     Proj = "elish-touch.vcxproj";    Sys = "elish-touch.sys";    Infs = @("elish-touch.inf"); UseMakeCat = $false },
    @{ OutName = "07_elish-keyboard";  Name = "elish-keyboard";  Proj = "elish-keyboard.vcxproj"; Sys = "elish-keyboard.sys"; Infs = @("elish-keyboard.inf"); UseMakeCat = $false },
    @{ OutName = "08_elish-audio";     Name = "elish-audio";     Proj = "elish-audio.vcxproj";    Sys = "elish-audio.sys";    Infs = @("elish-audio.inf"); UseMakeCat = $false },
    @{ OutName = "09_elish-sensors";   Name = "elish-sensors";   Proj = "elish-sensors.vcxproj";  Sys = "elish-sensors.sys";  Infs = @("elish-sensors.inf"); UseMakeCat = $false },
    @{ OutName = "10_elish-gps";       Name = "elish-gps";       Proj = "elish-gps.vcxproj";      Sys = "elish-gps.sys";      Infs = @("elish-gps.inf"); UseMakeCat = $false },
    @{ OutName = "11_elish-otg";       Name = "elish-otg";       Proj = "elish-otg.vcxproj";      Sys = "elish-otg.sys";      Infs = @(); UseMakeCat = $false },
    @{ OutName = "12_elish-torch";     Name = "elish-torch";     Proj = "elish-torch.vcxproj";    Sys = "elish-torch.sys";    Infs = @("elish-torch.inf"); UseMakeCat = $false },
    @{ OutName = "13_elish-usb-inbox"; Name = "elish-usb-inbox"; Proj = $null;                    Sys = $null;                Infs = @("elishusb.inf", "elishhid.inf", "elishnet.inf"); UseMakeCat = $true },
    @{ OutName = "14_elish-null";      Name = "elish-null";      Proj = $null;                    Sys = $null;                Infs = @("elish-null.inf"); UseMakeCat = $false },
    @{ OutName = "15_elish-rtc";       Name = "elish-rtc";       Proj = "elish-rtc.vcxproj";      Sys = "elish-rtc.sys";      Infs = @(); UseMakeCat = $false },
    @{ OutName = "16_elish-rgpu";      Name = "elish-rgpu";      Proj = $null;                    Sys = $null;                Infs = @(); UseMakeCat = $false; Custom = $true },
    @{ OutName = "17_elish-venus";     Name = "elish-venus";     Proj = "elish-venus.vcxproj";    Sys = "elish-venus.sys";    Infs = @("elish-venus.inf"); UseMakeCat = $false }
)

# Remove stale output dirs while preserving standalone packages not listed in $Drivers.
$KeepDirs = ($Drivers | ForEach-Object { $_.OutName }) + $PreservedDirs
Get-ChildItem $OutBase -Directory -ErrorAction SilentlyContinue | Where-Object {
    $_.Name -notin $KeepDirs
} | ForEach-Object {
    Remove-Item $_.FullName -Recurse -Force
}

$DriversToBuild = $Drivers
$partialGpuBuilds = @()
if ($Only -and $Only.Count -gt 0) {
    $DriversToBuild = @($Drivers | Where-Object {
        $cand = $_
        $Only | Where-Object { $cand.OutName -like $_ -or $cand.Name -like $_ }
    })
    Write-Host ("Filtering build (-Only): {0}" -f (($DriversToBuild | ForEach-Object { $_.OutName }) -join ", ")) -ForegroundColor Yellow
}

foreach ($d in $DriversToBuild) {
    $src = Join-Path $SourcesDir $d.Name
    $dst = Join-Path $OutBase $d.OutName
    Write-Host "
=== Building $($d.OutName) ($($d.Name)) ===" -ForegroundColor Cyan

    if (-not $d.Custom -and (Test-Path $dst)) {
        Remove-Item $dst -Recurse -Force
    }
    New-Item -ItemType Directory -Path $dst -Force | Out-Null

    Push-Location $src
    try {
        if ($d.Custom) {
            $gpuPayload = @(
                'system32\elish_d3d11umd.dll', 'system32\elish_d3d11umd_x64.dll',
                'syswow64\elish_d3d11umd_x86.dll', 'system32\vulkan_freedreno.dll',
                'system32\vulkan_freedreno_x64.dll', 'syswow64\vulkan_freedreno_x86.dll',
                'system32\freedreno_icd.aarch64.json', 'system32\freedreno_icd.x64.json',
                'syswow64\freedreno_icd.x86.json'
            )
            $missingGpuPayload = @($gpuPayload | Where-Object { -not (Test-Path (Join-Path $dst $_)) })
            if ($BuildMesa -and $mesaComponentSelection -notcontains 'All') {
                $selectedPayload = @()
                if ($mesaComponentSelection -contains 'DXVK') {
                    $selectedPayload += @('system32\elish_d3d11umd.dll', 'system32\elish_d3d11umd_x64.dll', 'syswow64\elish_d3d11umd_x86.dll')
                }
                if ($mesaComponentSelection -contains 'Turnip') {
                    $selectedPayload += @('system32\vulkan_freedreno.dll', 'system32\vulkan_freedreno_x64.dll', 'syswow64\vulkan_freedreno_x86.dll', 'system32\freedreno_icd.aarch64.json', 'system32\freedreno_icd.x64.json', 'syswow64\freedreno_icd.x86.json')
                }
                $missingUnselected = @($missingGpuPayload | Where-Object { $_ -notin $selectedPayload })
                if ($missingUnselected.Count -gt 0) {
                    Write-Warning ("Selective Mesa build requested ({0}); the unselected component is not present yet: {1}. The selected component will still be built; cached outputs for the other component will be reused when available. KMD package signing/CAT generation will be deferred only if the complete payload is still missing afterward." -f ($mesaComponentSelection -join ', '), ($missingUnselected -join ', '))
                }
            }
            if ($BuildMesa -or $ForceMesaSource -or $missingGpuPayload.Count -gt 0) {
                Write-Host ("Building GPU user-mode component(s): {0}..." -f ($mesaComponentSelection -join ', ')) -ForegroundColor Cyan
                # IMPORTANT: use a hashtable for PowerShell script-to-script named-parameter
                # forwarding. Array splatting here is positional and can bind the literal
                # '-Components' token to build-mesa.ps1's $LlvmBin parameter, which then
                # resolves to C:\Windows\System32\-Components.
                $mesaBuildParams = @{
                    OutputDirectory = $dst
                    Components = [string[]]$mesaComponentSelection
                }
                if ($ForceMesaSource) { $mesaBuildParams['ForceMesaSource'] = $true }
                if ($BuildMesa) { $mesaBuildParams['CleanBuildDirectories'] = $true }
                if (-not [string]::IsNullOrWhiteSpace($LlvmBin)) { $mesaBuildParams['LlvmBin'] = $LlvmBin }
                $mesaBuildScript = Join-Path $src 'build-mesa.ps1'
                & $mesaBuildScript @mesaBuildParams
                if (-not $?) { throw "Elish DXVK/Turnip UMD build failed" }
            }

            # Build metadata is local developer output, never part of the DriverStore package.
            $buildInfoLocal = Join-Path $src 'out\build-info\GPU_BUILD_INFO.txt'
            $buildInfoLegacy = Join-Path $dst 'GPU_BUILD_INFO.txt'
            if ((Test-Path -LiteralPath $buildInfoLegacy -PathType Leaf) -and
                -not (Test-Path -LiteralPath $buildInfoLocal -PathType Leaf)) {
                New-Item -ItemType Directory -Path (Split-Path -Parent $buildInfoLocal) -Force | Out-Null
                Copy-Item -LiteralPath $buildInfoLegacy -Destination $buildInfoLocal -Force
            }
            Remove-Item -LiteralPath $buildInfoLegacy -Force -ErrorAction SilentlyContinue

            # Always repair the architecture-to-ICD mapping, including KMD-only builds.
            # This corrects stale x64 manifests left by older incremental build scripts.
            $icdPackageSpecs = @(
                @{ Directory = 'system32'; Manifest = 'freedreno_icd.aarch64.json'; Library = 'vulkan_freedreno.dll'; Arch = '64' },
                @{ Directory = 'system32'; Manifest = 'freedreno_icd.x64.json'; Library = 'vulkan_freedreno_x64.dll'; Arch = '64' },
                @{ Directory = 'syswow64'; Manifest = 'freedreno_icd.x86.json'; Library = 'vulkan_freedreno_x86.dll'; Arch = '32' }
            )
            foreach ($spec in $icdPackageSpecs) {
                $manifestPath = Join-Path (Join-Path $dst $spec.Directory) $spec.Manifest
                $libraryPath = Join-Path (Join-Path $dst $spec.Directory) $spec.Library
                if (Test-Path -LiteralPath $libraryPath -PathType Leaf) {
                    $manifestObject = [ordered]@{
                        file_format_version = '1.0.0'
                        ICD = [ordered]@{
                            library_arch = $spec.Arch
                            library_path = ('.\' + $spec.Library)
                            api_version = '1.3.0'
                        }
                    }
                    $manifestText = $manifestObject | ConvertTo-Json -Depth 4 -Compress
                    [IO.File]::WriteAllText($manifestPath, $manifestText, [Text.UTF8Encoding]::new($false))
                    $manifestCheck = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
                    if ($manifestCheck.ICD.library_path -ne ('.\' + $spec.Library) -or $manifestCheck.ICD.library_arch -ne $spec.Arch) {
                        throw "Vulkan ICD manifest mapping is invalid after normalization: $manifestPath"
                    }
                    Write-Host ("[ICD] {0} -> {1}" -f $spec.Manifest, $spec.Library) -ForegroundColor DarkGray
                }
            }

            & (Join-Path $src "build.ps1") -Out (Join-Path $src "out") -PackageDirectory $dst
            if ($LASTEXITCODE -and $LASTEXITCODE -ne 0) { throw "elish-rgpu KMD build failed" }
            if (-not (Test-Path (Join-Path $dst "elishrgpu.sys"))) { throw "elishrgpu.sys missing from package" }
            foreach ($firmware in @('a650_gmu.bin', 'a650_sqe.fw', 'a650_zap.elf')) {
                if (-not (Test-Path (Join-Path $dst $firmware))) { throw "Required Elish Adreno 650 firmware missing from $dst : $firmware" }
            }

            # A component-only first build may intentionally leave the other component absent.
            # Keep the selected component and KMD build outputs, but never sign or catalog an
            # incomplete package. A later complementary component build will finalize it.
            $missingGpuPayloadAfterBuild = @($gpuPayload | Where-Object { -not (Test-Path -LiteralPath (Join-Path $dst $_) -PathType Leaf) })
            if ($missingGpuPayloadAfterBuild.Count -gt 0) {
                if ($BuildMesa -and $mesaComponentSelection -notcontains 'All' -and $mesaComponentSelection.Count -lt 2) {
                    $rgpuInfPartial = Join-Path $dst 'elishrgpu.inf'
                    Set-InfDriverVer -Path $rgpuInfPartial
                    # Invalidate any stale catalog before further validation; keep the marker
                    # even when InfVerif fails so the installer cannot treat this as complete.
                    Get-ChildItem -LiteralPath $dst -Filter '*.cat' -File -ErrorAction SilentlyContinue | Remove-Item -Force
                    $incompleteMarker = Join-Path $dst 'GPU_PACKAGE_INCOMPLETE.txt'
                    $markerLines = @(
                        'This is an intentionally partial Elish GPU component build.',
                        "Selected components: $($mesaComponentSelection -join ', ')",
                        'Missing required payload:'
                    )
                    $markerLines += $missingGpuPayloadAfterBuild
                    [IO.File]::WriteAllLines($incompleteMarker, [string[]]$markerLines, [Text.UTF8Encoding]::new($false))
                    & $InfVerif /v $rgpuInfPartial
                    if ($LASTEXITCODE -ne 0) { throw "InfVerif failed for partial elish-rgpu build: $rgpuInfPartial" }
                    $partialGpuBuilds += [pscustomobject]@{
                        Package = $dst
                        Components = ($mesaComponentSelection -join ', ')
                        Missing = $missingGpuPayloadAfterBuild
                    }
                    $remainingComponents = @()
                    if ($missingGpuPayloadAfterBuild | Where-Object { $_ -like '*elish_d3d11umd*' }) { $remainingComponents += 'DXVK' }
                    if ($missingGpuPayloadAfterBuild | Where-Object { $_ -like '*vulkan_freedreno*' -or $_ -like '*freedreno_icd*' }) { $remainingComponents += 'Turnip' }
                    if ($remainingComponents.Count -eq 0) { $remainingComponents = @('All') }
                    $remainingComponentArg = if ($remainingComponents -contains 'All') { 'All' } else { $remainingComponents -join ',' }
                    Write-Warning "GPU component build completed, but the package is intentionally incomplete. KMD was compiled; SYS signing and CAT generation were deferred. Do not install this package yet."
                    Write-Host "Missing payload: $($missingGpuPayloadAfterBuild -join ', ')" -ForegroundColor Yellow
                    Write-Host "Partial output -> $dst" -ForegroundColor Yellow
                    Write-Host ("Build the remaining component(s): .\Install\build-all.ps1 -Only 16_elish-rgpu -BuildMesa -MesaComponents {0}" -f $remainingComponentArg) -ForegroundColor Yellow
                    continue
                }
                throw "GPU payload missing from package after build: $($missingGpuPayloadAfterBuild -join ', ')"
            }
            Remove-Item -LiteralPath (Join-Path $dst 'GPU_PACKAGE_INCOMPLETE.txt') -Force -ErrorAction SilentlyContinue
            # Remove the old CAT before changing/signing SYS so a signing failure cannot
            # leave a stale catalog that appears to match the newly linked KMD.
            Remove-Item -LiteralPath (Join-Path $dst 'elishrgpu.cat') -Force -ErrorAction SilentlyContinue
            signtool sign /fd SHA256 /sha1 $SignSha1 (Join-Path $dst "elishrgpu.sys")
            if ($LASTEXITCODE -ne 0) { throw "signtool failed for elishrgpu.sys" }
            $rgpuInf = Join-Path $dst "elishrgpu.inf"
            Set-InfDriverVer -Path $rgpuInf
            & $InfVerif /v $rgpuInf
            if ($LASTEXITCODE -ne 0) { throw "InfVerif failed for elish-rgpu; package was not cataloged or signed" }
            Remove-Item (Join-Path $dst 'elishrgpu.cat') -Force -ErrorAction SilentlyContinue
            & $Inf2Cat /os:Server10_arm64 /driver:$dst
            if ($LASTEXITCODE -ne 0) { throw "Inf2Cat failed for elish-rgpu" }
            Get-ChildItem $dst -Filter "*.cat" | ForEach-Object { signtool sign /fd SHA256 /sha1 $SignSha1 $_.FullName; if ($LASTEXITCODE -ne 0) { throw "CAT signing failed" } }
            foreach ($legacyOutput in @((Join-Path $src 'out\package-r'), (Join-Path $src 'out\mesa-package'))) {
                if (Test-Path $legacyOutput) { Remove-Item $legacyOutput -Recurse -Force }
            }
            continue
        }
        if ($d.Proj) {
            msbuild $d.Proj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=false
            if ($LASTEXITCODE -ne 0) { throw "MSBuild failed for $($d.Name)" }
        }

        if ($d.Sys) {
            $projSub = if ($d.Proj) { Split-Path -Parent $d.Proj } else { "" }
            $sysPath = Join-Path $src "ARM64\Release\$($d.Sys)"
            if (-not (Test-Path $sysPath) -and $projSub) {
                $sysPath = Join-Path (Join-Path $src $projSub) "ARM64\Release\$($d.Sys)"
            }
            Copy-Item $sysPath $dst -Force
            # Embedded signature is required for boot-start drivers (e.g. elishpep.sys) checked by winload
            $dstSys = Join-Path $dst $d.Sys
            signtool sign /fd SHA256 /sha1 $SignSha1 $dstSys
            if ($LASTEXITCODE -ne 0) { throw "signtool (.sys) failed for $($d.Name)" }
        }

        if ($d.Infs -and $d.Infs.Count -gt 0) {
            if ($d.UseMakeCat) {
                # Generate individual .cat per INF via makecat.exe (avoids Inf2Cat B2.6.4.9 error on USB\Class_* compatible IDs)
                foreach ($inf in $d.Infs) {
                    $base = [System.IO.Path]::GetFileNameWithoutExtension($inf)
                    $subDst = Join-Path $dst $base
                    New-Item -ItemType Directory -Path $subDst -Force | Out-Null
                    $dstInf = Join-Path $subDst $inf
                    Copy-Item (Join-Path $src $inf) $dstInf -Force
                    $infText = [System.IO.File]::ReadAllText($dstInf)
                    $infText = $infText.Replace('$ARCH$', 'arm64')
                    [System.IO.File]::WriteAllText($dstInf, $infText, [System.Text.UTF8Encoding]::new($false))
                    Set-InfDriverVer -Path $dstInf

                    $catName = "$base.cat"
                    $cdfPath = Join-Path $subDst "$base.cdf"
                    $cdfContent = @"
[CatalogHeader]
Name=$catName
ResultDir=$subDst
CatalogVersion=2
HashAlgorithms=SHA256

[CatalogFiles]
<HASH>$inf=$subDst\$inf
"@
                    Set-Content -Path $cdfPath -Value $cdfContent -Encoding ASCII
                    & $MakeCat $cdfPath
                    if ($LASTEXITCODE -ne 0) { throw "makecat failed for $inf" }
                    Remove-Item $cdfPath -Force -ErrorAction SilentlyContinue

                    $catPath = Join-Path $subDst $catName
                    signtool sign /fd SHA256 /sha1 $SignSha1 $catPath
                    if ($LASTEXITCODE -ne 0) { throw "signtool (.cat) failed for $inf" }
                }
            } else {
                foreach ($inf in $d.Infs) {
                    $projSub     = if ($d.Proj) { Split-Path -Parent $d.Proj } else { "" }
                    $targetBase  = if ($d.Sys) { [System.IO.Path]::GetFileNameWithoutExtension($d.Sys) } else { $d.Name }
                    $stampedInf1 = Join-Path $src "ARM64\Release\$($d.Name)\$inf"
                    $stampedInf2 = Join-Path $src "ARM64\Release\$inf"
                    $stampedInf3 = if ($projSub) { Join-Path (Join-Path $src $projSub) "ARM64\Release\$targetBase\$inf" } else { "" }
                    $stampedInf4 = if ($projSub) { Join-Path (Join-Path $src $projSub) "ARM64\Release\$inf" } else { "" }
                    $rawInf      = Join-Path $src $inf
                    if (Test-Path $stampedInf1) {
                        Copy-Item $stampedInf1 $dst -Force
                    } elseif (Test-Path $stampedInf2) {
                        Copy-Item $stampedInf2 $dst -Force
                    } elseif ($stampedInf3 -and (Test-Path $stampedInf3)) {
                        Copy-Item $stampedInf3 $dst -Force
                    } elseif ($stampedInf4 -and (Test-Path $stampedInf4)) {
                        Copy-Item $stampedInf4 $dst -Force
                    } else {
                        Copy-Item $rawInf $dst -Force
                    }
                }

                foreach ($inf in $d.Infs) {
                    $dstInf = Join-Path $dst $inf
                    if (Test-Path $dstInf) {
                        Set-InfDriverVer -Path $dstInf
                    }
                }

                & $Inf2Cat /os:Server10_arm64 /driver:$dst
                if ($LASTEXITCODE -ne 0) { throw "Inf2Cat failed for $($d.Name)" }

                Get-ChildItem $dst -Filter "*.cat" | ForEach-Object {
                    signtool sign /fd SHA256 /sha1 $SignSha1 $_.FullName
                    if ($LASTEXITCODE -ne 0) { throw "signtool (.cat) failed for $($d.Name)" }
                }
            }
        }

        Write-Host "Output -> $dst" -ForegroundColor Green
    } finally {
        Pop-Location
        # Clean intermediate ARM64 build directories under Sources to keep repo clean
        Get-ChildItem $src -Directory -Filter "ARM64" -Recurse -ErrorAction SilentlyContinue | ForEach-Object {
            Remove-Item $_.FullName -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

# Build the PEP from Sources and package the output under the legacy qcpep service filename.
$buildPep = (-not $Only -or $Only.Count -eq 0 -or ($Only | Where-Object { "01_elish-pep" -like $_ -or "elish-pep" -like $_ }))
$pepDir = Join-Path $OutBase "01_elish-pep"
if ($buildPep) {
    $pepSrc = Join-Path $SourcesDir "elish-pep"
    $pepProj = Join-Path $pepSrc "qcpep8250\elish-pep.vcxproj"
    New-Item -ItemType Directory -Path $pepDir -Force | Out-Null
    Get-ChildItem $pepDir -File -ErrorAction SilentlyContinue | Remove-Item -Force
    msbuild $pepProj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=false
    if ($LASTEXITCODE -ne 0) { throw "MSBuild failed for elish-pep" }
    $pepBuilt = Join-Path $pepSrc "ARM64\Release\elish-pep.sys"
    if (-not (Test-Path $pepBuilt)) { throw "elish-pep.sys not found: $pepBuilt" }
    Copy-Item $pepBuilt (Join-Path $pepDir "qcpep.sys") -Force
    Copy-Item (Join-Path $pepSrc "qcpep8250.inf") (Join-Path $pepDir "qcpep8250.inf") -Force
    $pepInf = Join-Path $pepDir "qcpep8250.inf"
    Set-InfDriverVer -Path $pepInf
    signtool sign /fd SHA256 /sha1 $SignSha1 (Join-Path $pepDir "qcpep.sys")
    if ($LASTEXITCODE -ne 0) { throw "signtool failed for elish-pep" }
    Remove-Item (Join-Path $pepDir "qcpep.cat") -Force -ErrorAction SilentlyContinue
    & $Inf2Cat /os:Server10_arm64 /driver:$pepDir
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path (Join-Path $pepDir "qcpep.cat"))) { throw "Inf2Cat failed for elish-pep" }
    signtool sign /fd SHA256 /sha1 $SignSha1 (Join-Path $pepDir "qcpep.cat")
    if ($LASTEXITCODE -ne 0) { throw "catalog signing failed for elish-pep" }
    Get-ChildItem $pepSrc -Directory -Filter "ARM64" -Recurse -ErrorAction SilentlyContinue | ForEach-Object {
        Remove-Item $_.FullName -Recurse -Force -ErrorAction SilentlyContinue
    }
}
# Re-generate & sign catalog for 03_WLAN_QCA6390 (e.g. after replacing elish bdwlan.* BDF files)
$buildWlan = (-not $Only -or $Only.Count -eq 0 -or ($Only | Where-Object { "03_WLAN_QCA6390" -like $_ -or "*QCA6390*" -like $_ }))
$wlanDir = Join-Path $OutBase "03_WLAN_QCA6390"
if ($buildWlan -and (Test-Path $wlanDir)) {
    Write-Host "
=== Re-signing 03_WLAN_QCA6390 ===" -ForegroundColor Cyan
    $wlanSys = Join-Path $wlanDir "qcwlan6800sc81.sys"
    if (Test-Path $wlanSys) {
        signtool sign /fd SHA256 /sha1 $SignSha1 $wlanSys
        if ($LASTEXITCODE -ne 0) { throw "signtool (.sys) failed for 03_WLAN_QCA6390" }
    }
    Get-ChildItem $wlanDir -Filter "*.inf" | ForEach-Object {
        Set-InfDriverVer -Path $_.FullName
    }
    $wlanCat = Join-Path $wlanDir "qcwlan6800sc81.cat"
    Remove-Item $wlanCat -Force -ErrorAction SilentlyContinue
    & $Inf2Cat /os:Server10_arm64 /driver:$wlanDir
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $wlanCat)) {
        Write-Warning "Inf2Cat 未能生成 qcwlan6800sc81.cat，改用 makecat.exe 重新打包哈希..."
        $wlanCdf = Join-Path $wlanDir "qcwlan6800sc81.cdf"
        $fileLines = Get-ChildItem $wlanDir -File | Where-Object { $_.Extension -notin @(".cat", ".cdf") } | ForEach-Object {
            "<HASH>$($_.Name)=$($_.FullName)"
        }
        $wlanCdfContent = @"
[CatalogHeader]
Name=qcwlan6800sc81.cat
ResultDir=$wlanDir
CatalogVersion=2
HashAlgorithms=SHA256

[CatalogFiles]
$($fileLines -join "
")
"@
        Set-Content -Path $wlanCdf -Value $wlanCdfContent -Encoding ASCII
        & $MakeCat $wlanCdf
        if ($LASTEXITCODE -ne 0) { throw "makecat failed for 03_WLAN_QCA6390" }
        Remove-Item $wlanCdf -Force -ErrorAction SilentlyContinue
    }
    signtool sign /fd SHA256 /sha1 $SignSha1 $wlanCat
    if ($LASTEXITCODE -ne 0) { throw "signtool (.cat) failed for 03_WLAN_QCA6390" }
    Write-Host "Output -> $wlanCat" -ForegroundColor Green
}

# Generate Install\tools\elish_ca.reg directly from ElishTestDriverCert.cer (pure in-memory CERT_CONTEXT Blob)
$cerOutPath = Join-Path $OutBase "ElishTestDriverCert.cer"
$outRegPath = Join-Path $PSScriptRoot "tools\elish_ca.reg"
if (Test-Path $cerOutPath) {
    $regCert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($cerOutPath)
    $tp      = $regCert.Thumbprint.ToUpper()
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter($ms)
    try {
        $sha1 = $regCert.GetCertHash()
        $bw.Write([uint32]3)
        $bw.Write([uint32]1)
        $bw.Write([uint32]$sha1.Length)
        $bw.Write($sha1)

        $raw = $regCert.RawData
        $bw.Write([uint32]32)
        $bw.Write([uint32]1)
        $bw.Write([uint32]$raw.Length)
        $bw.Write($raw)
        $bw.Flush()
        $blobBytes = $ms.ToArray()
    } finally {
        $bw.Dispose()
        $ms.Dispose()
    }

    $hexList = $blobBytes | ForEach-Object { $_.ToString("x2") }
    $sb = New-Object System.Text.StringBuilder
    [void]$sb.Append('"Blob"=hex:')
    for ($i = 0; $i -lt $hexList.Count; $i++) {
        [void]$sb.Append($hexList[$i])
        if ($i -lt $hexList.Count - 1) {
            [void]$sb.Append(",")
            if ((($i + 1) % 25) -eq 0) {
                [void]$sb.Append("
  ")
            }
        }
    }
    $blobBlock = $sb.ToString()

    $outRegDir = Split-Path -Parent $outRegPath
    if (-not (Test-Path $outRegDir)) {
        New-Item -ItemType Directory -Path $outRegDir -Force | Out-Null
    }

    $regContent = @"
Windows Registry Editor Version 5.00

[HKEY_LOCAL_MACHINE\OFFSW\Microsoft\SystemCertificates\ROOT\Certificates\$tp]
$blobBlock

[HKEY_LOCAL_MACHINE\OFFSW\Microsoft\SystemCertificates\TrustedPublisher\Certificates\$tp]
$blobBlock

"@
    [System.IO.File]::WriteAllText($outRegPath, $regContent, [System.Text.Encoding]::Unicode)
    Write-Host "Exported Offline CA Reg -> $outRegPath (Thumbprint: $tp)" -ForegroundColor Green
}

if ($partialGpuBuilds.Count -gt 0) {
    Write-Warning 'Windows driver build finished with a PARTIAL GPU package. Selected UMD component(s) and KMD were compiled, but the package was not signed/cataloged because other UMD/ICD payloads are still missing.'
    foreach ($partial in $partialGpuBuilds) {
        Write-Warning ("Partial package: {0}`nSelected: {1}`nMissing: {2}" -f $partial.Package, $partial.Components, ($partial.Missing -join ', '))
    }
    Write-Host 'Build the missing GPU component(s) with -BuildMesa -MesaComponents <Turnip|DXVK|All>. The final complementary build will sign the KMD, generate the CAT, and remove GPU_PACKAGE_INCOMPLETE.txt.' -ForegroundColor Yellow
} else {
    Write-Host "
Platform\Kona 16 个驱动包、源码驱动、01_elish-pep、16_elish-rgpu 与 03_WLAN_QCA6390 均已处理，输出位于 Platform\Drivers\!" -ForegroundColor Green
}
