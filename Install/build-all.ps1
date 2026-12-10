param(
    [string]$CertName = "WDKTestCert Administrator",
    [string[]]$Only = @()
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot

# Use UTC date/time for DriverVer so Inf2Cat never rejects postdated local-time builds (22.9.7)
# and every build has a strictly newer monotonic version: yy.MMdd.HHmm.ss
$BuildUtc       = (Get-Date).ToUniversalTime()
$BuildDate      = $BuildUtc.ToString("MM/dd/yyyy")
$BuildVersion   = "{0}.{1}.{2}.{3}" -f [int]$BuildUtc.ToString("yy"), [int]$BuildUtc.ToString("MMdd"), [int]$BuildUtc.ToString("HHmm"), [int]$BuildUtc.ToString("ss")
$BuildDriverVer = "$BuildDate,$BuildVersion"
Write-Host "Build DriverVer (UTC): $BuildDriverVer" -ForegroundColor Cyan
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
    throw "未在 CurrentUser\My 或 LocalMachine\My 中找到匹配 '$CertName' 的证书！"
}
$SignSha1 = $cert.Thumbprint

# Prebuilt driver folders in Platform\Drivers\ that must be preserved (not built from Sources\)
$PrebuiltDirs = @("01_elish-pep", "03_WLAN_QCA6390")

# Ordered strictly by installation dependency priority (01..14; 03_WLAN_QCA6390 is prebuilt)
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
    @{ OutName = "16_elish-gpu";       Name = "elish-gpu";       Proj = "elish-gpu.vcxproj";      Sys = "elish-gpu.sys";      Infs = @(); UseMakeCat = $false },
    @{ OutName = "17_elish-rgpu";      Name = "elish-rgpu";      Proj = "elish-rgpu.vcxproj";     Sys = "elishrgpu.sys";      Infs = @("elishrgpu.inf"); UseMakeCat = $false; PreserveSubdirs = $true }
)

# Remove any stale directories from earlier numbering layouts (preserving prebuilt folders)
$KeepDirs = ($Drivers | ForEach-Object { $_.OutName }) + $PrebuiltDirs
Get-ChildItem $OutBase -Directory -ErrorAction SilentlyContinue | Where-Object {
    $_.Name -notin $KeepDirs
} | ForEach-Object {
    Remove-Item $_.FullName -Recurse -Force
}

$DriversToBuild = $Drivers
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
    Write-Host "`n=== Building $($d.OutName) ($($d.Name)) ===" -ForegroundColor Cyan

    if (Test-Path $dst) {
        if ($d.PreserveSubdirs) {
            Get-ChildItem $dst -File -ErrorAction SilentlyContinue | Remove-Item -Force
        } else {
            Remove-Item $dst -Recurse -Force
        }
    }
    New-Item -ItemType Directory -Path $dst -Force | Out-Null

    Push-Location $src
    try {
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
                        $infText = [regex]::Replace($infText, '(?im)^(\s*DriverVer\s*=\s*).*$', "`${1}$BuildDriverVer")
                    [System.IO.File]::WriteAllText($dstInf, $infText, [System.Text.UTF8Encoding]::new($false))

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
                        $infText = [System.IO.File]::ReadAllText($dstInf)
                        $infText = [regex]::Replace($infText, '(?im)^(\s*DriverVer\s*=\s*).*$', "`${1}$BuildDriverVer")
                        [System.IO.File]::WriteAllText($dstInf, $infText, [System.Text.UTF8Encoding]::new($false))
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

# Re-sign 01_elish-pep (prebuilt QualcommPEP SM8250 binary) with local test cert
$buildPep = (-not $Only -or $Only.Count -eq 0 -or ($Only | Where-Object { "01_elish-pep" -like $_ -or "elish-pep" -like $_ }))
$pepDir = Join-Path $OutBase "01_elish-pep"
if ($buildPep -and (Test-Path $pepDir)) {
    Write-Host "`n=== Re-signing 01_elish-pep ===" -ForegroundColor Cyan
    $pepSys = Join-Path $pepDir "qcpep.sys"
    if (Test-Path $pepSys) {
        signtool sign /fd SHA256 /sha1 $SignSha1 $pepSys
        if ($LASTEXITCODE -ne 0) { throw "signtool (.sys) failed for 01_elish-pep" }
    }
    Get-ChildItem $pepDir -Filter "*.inf" | ForEach-Object {
        $infText = [System.IO.File]::ReadAllText($_.FullName)
        $infText = [regex]::Replace($infText, '(?im)^(\s*DriverVer\s*=\s*).*$', "`${1}$BuildDriverVer")
        [System.IO.File]::WriteAllText($_.FullName, $infText, [System.Text.UTF8Encoding]::new($false))
    }
    $pepCat = Join-Path $pepDir "qcpep.cat"
    Remove-Item $pepCat -Force -ErrorAction SilentlyContinue
    & $Inf2Cat /os:Server10_arm64 /driver:$pepDir
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $pepCat)) { throw "Inf2Cat failed for 01_elish-pep" }
    signtool sign /fd SHA256 /sha1 $SignSha1 $pepCat
    if ($LASTEXITCODE -ne 0) { throw "signtool (.cat) failed for 01_elish-pep" }
    Write-Host "Output -> $pepCat" -ForegroundColor Green
}

# Re-generate & sign catalog for 03_WLAN_QCA6390 (e.g. after replacing elish bdwlan.* BDF files)
$buildWlan = (-not $Only -or $Only.Count -eq 0 -or ($Only | Where-Object { "03_WLAN_QCA6390" -like $_ -or "*QCA6390*" -like $_ }))
$wlanDir = Join-Path $OutBase "03_WLAN_QCA6390"
if ($buildWlan -and (Test-Path $wlanDir)) {
    Write-Host "`n=== Re-signing 03_WLAN_QCA6390 ===" -ForegroundColor Cyan
    $wlanSys = Join-Path $wlanDir "qcwlan6800sc81.sys"
    if (Test-Path $wlanSys) {
        signtool sign /fd SHA256 /sha1 $SignSha1 $wlanSys
        if ($LASTEXITCODE -ne 0) { throw "signtool (.sys) failed for 03_WLAN_QCA6390" }
    }
    Get-ChildItem $wlanDir -Filter "*.inf" | ForEach-Object {
        $infText = [System.IO.File]::ReadAllText($_.FullName)
        $infText = [regex]::Replace($infText, '(?im)^(\s*DriverVer\s*=\s*).*$', "`${1}$BuildDriverVer")
        [System.IO.File]::WriteAllText($_.FullName, $infText, [System.Text.Encoding]::Unicode)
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
$($fileLines -join "`r`n")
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
                [void]$sb.Append("`r`n  ")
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

Write-Host "`nAll 12 built driver packages + 01_elish-pep + 03_WLAN_QCA6390 are ready in Platform\Drivers\!" -ForegroundColor Green
