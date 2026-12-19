#Requires -Version 5.1
<#
.SYNOPSIS
  一次性采集 Elish A650 KMD、ACPI PnP 资源、内存与显示接管诊断。
.DESCRIPTION
  只读采集。特别区分 ROOT\ELISHGPU（WDDM KMD 软件枚举 PDO）与
  ACPI\QCOM253A / ACPI\QCOM2509（ACPI 设备 PDO）的资源，避免将两者的
  DXGK_DEVICE_INFO / WMI 资源列表混为一谈。最终生成目录和 ZIP。
#>
[CmdletBinding()]
param(
    [string]$OutputDirectory = (Join-Path $env:PUBLIC 'ElishGpuDiag')
)

$ErrorActionPreference = 'Continue'
$stamp = Get-Date -Format 'yyyyMMdd_HHmmss'
$root = Join-Path $OutputDirectory ("ElishGpuDiag_{0}" -f $stamp)
New-Item -ItemType Directory -Path $root -Force | Out-Null
$summary = Join-Path $root '00_summary.txt'

function Save-Text {
    param([string]$Name, [string]$Content)
    $path = Join-Path $root $Name
    $Content | Out-File -LiteralPath $path -Encoding UTF8 -Width 4096
}

function Add-Section {
    param([string]$Name, [object]$Data)
    $body = @($Data | Out-String -Width 4096) -join ''
    Save-Text -Name $Name -Content $body
}

$lines = New-Object System.Collections.Generic.List[string]
$lines.Add("Elish GPU diagnostics: $(Get-Date -Format o)")
$lines.Add("Computer: $env:COMPUTERNAME")
$lines.Add("PowerShell: $($PSVersionTable.PSVersion)")
$lines.Add('Read-only collection; no driver, registry, ACPI, or firmware settings were changed.')

# OS and real RAM inventory.
try {
    $cs = Get-CimInstance Win32_ComputerSystem -ErrorAction Stop
    $os = Get-CimInstance Win32_OperatingSystem -ErrorAction Stop
    $ram = [ordered]@{
        Manufacturer = $cs.Manufacturer
        Model = $cs.Model
        TotalPhysicalMemoryBytes = [uint64]$cs.TotalPhysicalMemory
        TotalVisibleMemoryKB = [uint64]$os.TotalVisibleMemorySize
        FreePhysicalMemoryKB = [uint64]$os.FreePhysicalMemory
    }
    Add-Section '01_system_memory.txt' $ram
    $lines.Add(("TotalPhysicalMemoryBytes={0}; TotalVisibleMemoryKB={1}" -f $ram.TotalPhysicalMemoryBytes, $ram.TotalVisibleMemoryKB))
} catch {
    $lines.Add("WARN: system memory query failed: $_")
}

# Gather PnP device details. Keep ROOT KMD PDO and ACPI function devices separate.
$targetPattern = '^(ROOT\\ELISHGPU|ACPI\\QCOM24A5|ACPI\\QCOM253A|ACPI\\VEN_QCOM&DEV_2509|ACPI\\QCOM2509|ACPI\\QCOM2519)'
$targets = @()
try {
    $targets = @(Get-PnpDevice -PresentOnly:$false -ErrorAction Stop |
        Where-Object { $_.InstanceId -match $targetPattern } |
        Sort-Object InstanceId)
} catch {
    $lines.Add("WARN: Get-PnpDevice failed: $_")
}
# Get-PnpDevice and Win32_PnPEntity do not always expose identical instance sets on
# Windows ARM64. Merge a CIM fallback by exact PNPDeviceID, preserving both views.
try {
    $wmiTargets = @(Get-CimInstance -ClassName Win32_PnPEntity -ErrorAction Stop |
        Where-Object { $_.PNPDeviceID -match $targetPattern })
    foreach ($wmi in $wmiTargets) {
        $id = [string]$wmi.PNPDeviceID
        if (-not ($targets | Where-Object { $_.InstanceId -eq $id })) {
            $targets += [pscustomobject]@{
                InstanceId = $id
                Class = $wmi.PNPClass
                FriendlyName = $wmi.Name
                Status = $wmi.Status
                Problem = $wmi.ConfigManagerErrorCode
                Source = 'Win32_PnPEntity fallback'
            }
        }
    }
    $targets = @($targets | Sort-Object InstanceId -Unique)
} catch {
    $lines.Add("WARN: Win32_PnPEntity fallback failed: $_")
}

$deviceSummary = New-Object System.Collections.Generic.List[object]
$allAllocations = @()
try {
    $allAllocations = @(Get-CimInstance -ClassName Win32_PnPAllocatedResource -ErrorAction Stop)
} catch {
    $lines.Add("WARN: Win32_PnPAllocatedResource query failed: $_")
}

foreach ($dev in $targets) {
    $id = [string]$dev.InstanceId
    $safe = ($id -replace '[^A-Za-z0-9_.-]', '_')
    $deviceSummary.Add([pscustomobject]@{
        InstanceId = $id
        Class = $dev.Class
        FriendlyName = $dev.FriendlyName
        Status = $dev.Status
        Problem = $dev.Problem
    })

    $detail = New-Object System.Collections.Generic.List[string]
    $detail.Add(($dev | Format-List * | Out-String -Width 4096))
    try {
        $props = @(Get-PnpDeviceProperty -InstanceId $id -ErrorAction Stop |
            Where-Object { $_.KeyName -match 'HardwareIds|ProblemCode|LocationPaths|BusReportedDeviceDesc|Resources|Resource' })
        $detail.Add("`r`n--- PnP device properties ---`r`n")
        $detail.Add(($props | Format-List * | Out-String -Width 4096))
    } catch {
        $detail.Add("PnP property query warning: $_")
    }

    # Win32_PnPAllocatedResource associates a Win32_PnPEntity with CIM_SystemResource.
    # Use the instance association first; retain raw association paths as a fallback.
    try {
        $wmiDev = Get-CimInstance -ClassName Win32_PnPEntity -Filter ("DeviceID='{0}'" -f ($id.Replace("'", "''"))) -ErrorAction Stop
        if ($null -ne $wmiDev) {
            $resources = @(Get-CimAssociatedInstance -InputObject $wmiDev -Association Win32_PnPAllocatedResource -ErrorAction Stop)
            $detail.Add("`r`n--- Associated CIM_SystemResource instances ---`r`n")
            if ($resources.Count -gt 0) {
                $detail.Add(($resources | Format-List * | Out-String -Width 4096))
            } else {
                $detail.Add('No associated CIM_SystemResource instances were returned.')
            }
        } else {
            $detail.Add('Win32_PnPEntity instance not found for this PnP ID.')
        }
    } catch {
        $detail.Add("Get-CimAssociatedInstance warning: $_")
    }

    $needle = ($id -split '\\')[-1]
    $rawAssoc = @($allAllocations | Where-Object {
        $dep = [string]$_.Dependent
        $dep.IndexOf($id, [StringComparison]::OrdinalIgnoreCase) -ge 0 -or
        $dep.IndexOf($needle, [StringComparison]::OrdinalIgnoreCase) -ge 0
    } | Select-Object Antecedent, Dependent)
    $detail.Add("`r`n--- Raw Win32_PnPAllocatedResource association paths ---`r`n")
    if ($rawAssoc.Count -gt 0) {
        $detail.Add(($rawAssoc | Format-List * | Out-String -Width 4096))
    } else {
        $detail.Add('No matching Win32_PnPAllocatedResource association path found.')
    }
    Save-Text -Name ("PnP_{0}.txt" -f $safe) -Content ($detail -join "`r`n")
}

Add-Section '02_target_pnp_devices.txt' $deviceSummary
$deviceSummary | ConvertTo-Json -Depth 8 | Out-File -LiteralPath (Join-Path $root '02_target_pnp_devices.json') -Encoding UTF8 -Width 4096
$targets | ConvertTo-Json -Depth 8 | Out-File -LiteralPath (Join-Path $root '02_target_pnp_raw.json') -Encoding UTF8 -Width 4096

# Full association table is useful when the association provider exposes only raw references.
if ($allAllocations.Count -gt 0) {
    Add-Section '03_all_pnp_allocated_resources.txt' ($allAllocations | Select-Object Antecedent, Dependent)
    ($allAllocations | Select-Object Antecedent, Dependent) | ConvertTo-Json -Depth 8 |
        Out-File -LiteralPath (Join-Path $root '03_all_pnp_allocated_resources.json') -Encoding UTF8 -Width 4096
}

# Driver and display state.
try {
    $services = foreach ($path in @(
        'HKLM:\SYSTEM\CurrentControlSet\Services\elishrgpu',
        'HKLM:\SYSTEM\CurrentControlSet\Services\elishrgpu\Parameters',
        'HKLM:\SYSTEM\CurrentControlSet\Services\BasicDisplay'
    )) {
        if (Test-Path $path) {
            [pscustomobject]@{ Path = $path; Values = (Get-ItemProperty -LiteralPath $path | Out-String -Width 4096) }
        }
    }
    Add-Section '04_driver_registry_state.txt' $services
} catch {
    $lines.Add("WARN: driver registry query failed: $_")
}

try {
    $display = @(Get-PnpDevice -PresentOnly:$false -ErrorAction Stop |
        Where-Object { $_.Class -in @('Display', 'Monitor') -or $_.FriendlyName -match 'Basic Display|Adreno|Elish' } |
        Select-Object Class, FriendlyName, InstanceId, Status, Problem)
    Add-Section '05_display_pnp_state.txt' $display
} catch {
    $lines.Add("WARN: display PnP query failed: $_")
}

# Copy current project logs, including alternating KMD ring logs.
$logCandidates = @(
    (Join-Path $env:windir 'elish-gpu-kmd*.log'),
    (Join-Path $env:windir 'elish-gmu-kmd*.log'),
    (Join-Path $env:PUBLIC 'elish_d3d11_umd.log')
)
$copied = New-Object System.Collections.Generic.List[string]
foreach ($pattern in $logCandidates) {
    foreach ($file in @(Get-ChildItem -Path $pattern -File -ErrorAction SilentlyContinue)) {
        try {
            Copy-Item -LiteralPath $file.FullName -Destination $root -Force
            $copied.Add($file.Name)
        } catch {
            $lines.Add("WARN: log copy failed for $($file.FullName): $_")
        }
    }
}
$lines.Add("CopiedLogs=$($copied -join ', ')")

# Extract SetupAPI entries relevant to the target adapters without copying the entire log.
$setupLog = Join-Path $env:windir 'INF\setupapi.dev.log'
if (Test-Path $setupLog) {
    try {
        $matches = Select-String -Path $setupLog -Pattern 'QCOM24A5|QCOM253A|VEN_QCOM&DEV_2509|QCOM2509|QCOM2519|ROOT\\ELISHGPU|elishrgpu' -Context 2,4
        Add-Section '06_setupapi_gpu_matches.txt' $matches
    } catch {
        $lines.Add("WARN: SetupAPI search failed: $_")
    }
}

# Basic firmware/device identity hints from the registry and device enumeration.
try {
    $lines.Add("PnpTargetCount=$($targets.Count)")
    $lines.Add("WmiAllocatedResourceCount=$($allAllocations.Count)")
    $lines.Add('Device identity reminder: ROOT\ELISHGPU is the WDDM KMD software-enumerated PDO; ACPI\QCOM24A5 is UFS; ACPI\QCOM253A is GPU; ACPI\VEN_QCOM&DEV_2509 entries include the separate Apps/Adreno SMMU PDOs.')
} catch { }
Save-Text -Name '00_summary.txt' -Content ($lines -join "`r`n")

$zip = "$root.zip"
try {
    Compress-Archive -Path (Join-Path $root '*') -DestinationPath $zip -Force
    Write-Host "Elish GPU diagnostics saved to: $root" -ForegroundColor Green
    Write-Host "ZIP: $zip" -ForegroundColor Green
} catch {
    Write-Warning "Could not create ZIP: $_"
    Write-Host "Diagnostics folder: $root"
}
