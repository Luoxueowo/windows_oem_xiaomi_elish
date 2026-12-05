param(
    [string]$CertName = "WDKTestCert Administrator"
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
$SourcesDir = Join-Path $RepoRoot "Sources"
$OutBase = Join-Path $RepoRoot "Platform\Drivers"

$Inf2Cat = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin\*\x86\inf2cat.exe" -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending | Select-Object -First 1 -ExpandProperty FullName
if (-not $Inf2Cat) { throw "inf2cat.exe not found under Windows Kits\10\bin" }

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
    Write-Warning "未在 CurrentUser\My 或 LocalMachine\My 中找到匹配 '$CertName' 的证书，跳过导出 ElishTestDriverCert.cer"
}

# Prebuilt driver folders in Platform\Drivers\ that must be preserved (not built from Sources\)
$PrebuiltDirs = @("03_WLAN_QCA6390")

# Ordered strictly by installation dependency priority (01..14; 03_WLAN_QCA6390 is prebuilt)
$Drivers = @(
    @{ OutName = "01_elish-pep";       Name = "elish-pep";       Proj = "elishpep.vcxproj";       Sys = "elishpep.sys";       Infs = @("elishpep.inf"); UseMakeCat = $false },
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
    @{ OutName = "14_elish-null";      Name = "elish-null";      Proj = $null;                    Sys = $null;                Infs = @("elish-null.inf"); UseMakeCat = $false }
)

# Remove any stale directories from earlier numbering layouts (preserving prebuilt folders)
$KeepDirs = ($Drivers | ForEach-Object { $_.OutName }) + $PrebuiltDirs
Get-ChildItem $OutBase -Directory -ErrorAction SilentlyContinue | Where-Object {
    $_.Name -notin $KeepDirs
} | ForEach-Object {
    Remove-Item $_.FullName -Recurse -Force
}

foreach ($d in $Drivers) {
    $src = Join-Path $SourcesDir $d.Name
    $dst = Join-Path $OutBase $d.OutName
    Write-Host "`n=== Building $($d.OutName) ($($d.Name)) ===" -ForegroundColor Cyan

    if (Test-Path $dst) { Remove-Item $dst -Recurse -Force }
    New-Item -ItemType Directory -Path $dst -Force | Out-Null

    Push-Location $src
    try {
        if ($d.Proj) {
            msbuild $d.Proj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=false
            if ($LASTEXITCODE -ne 0) { throw "MSBuild failed for $($d.Name)" }
        }

        if ($d.Sys) {
            $sysPath = Join-Path $src "ARM64\Release\$($d.Sys)"
            Copy-Item $sysPath $dst -Force
            # Embedded signature is required for boot-start drivers (e.g. elishpep.sys) checked by winload
            $dstSys = Join-Path $dst $d.Sys
            signtool sign /fd SHA256 /n $CertName $dstSys
            if ($LASTEXITCODE -ne 0) { throw "signtool (.sys) failed for $($d.Name)" }
        }

        if ($d.Infs -and $d.Infs.Count -gt 0) {
            if ($d.UseMakeCat) {
                # Generate individual .cat per INF via makecat.exe (avoids Inf2Cat B2.6.4.9 error on USB\Class_* compatible IDs)
                foreach ($inf in $d.Infs) {
                    $base = [System.IO.Path]::GetFileNameWithoutExtension($inf)
                    $subDst = Join-Path $dst $base
                    New-Item -ItemType Directory -Path $subDst -Force | Out-Null
                    Copy-Item (Join-Path $src $inf) $subDst -Force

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
                    signtool sign /fd SHA256 /n $CertName $catPath
                    if ($LASTEXITCODE -ne 0) { throw "signtool (.cat) failed for $inf" }
                }
            } else {
                foreach ($inf in $d.Infs) {
                    $stampedInf1 = Join-Path $src "ARM64\Release\$($d.Name)\$inf"
                    $stampedInf2 = Join-Path $src "ARM64\Release\$inf"
                    $rawInf      = Join-Path $src $inf
                    if (Test-Path $stampedInf1) {
                        Copy-Item $stampedInf1 $dst -Force
                    } elseif (Test-Path $stampedInf2) {
                        Copy-Item $stampedInf2 $dst -Force
                    } else {
                        Copy-Item $rawInf $dst -Force
                    }
                }

                & $Inf2Cat /os:Server10_arm64 /driver:$dst
                if ($LASTEXITCODE -ne 0) { throw "Inf2Cat failed for $($d.Name)" }

                Get-ChildItem $dst -Filter "*.cat" | ForEach-Object {
                    signtool sign /fd SHA256 /n $CertName $_.FullName
                    if ($LASTEXITCODE -ne 0) { throw "signtool (.cat) failed for $($d.Name)" }
                }
            }
        }

        Write-Host "Output -> $dst" -ForegroundColor Green
    } finally {
        Pop-Location
    }
}

Write-Host "`nAll 13 built driver packages + 03_WLAN_QCA6390 are ready in Platform\Drivers\!" -ForegroundColor Green
