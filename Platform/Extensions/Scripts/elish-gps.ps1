# Xiaomi Pad 5 Pro (elish) AG3335 GNSS Switch & NMEA Test Script
param(
    [ValidateSet("on", "off", "status", "test")]
    [string]$Action = "status",
    [int]$Seconds = 15,
    [string]$Port = ""
)

$regPath = "HKLM:\SYSTEM\CurrentControlSet\Services\elish-gps\Parameters"

switch ($Action) {
    "on" {
        New-Item -Path $regPath -Force | Out-Null
        Set-ItemProperty -Path $regPath -Name "Enabled" -Value 1 -Type DWord
        Write-Host "GPS enabled (GNSS will power on within 1s)."
    }
    "off" {
        New-Item -Path $regPath -Force | Out-Null
        Set-ItemProperty -Path $regPath -Name "Enabled" -Value 0 -Type DWord
        Write-Host "GPS disabled (GNSS will power off within 1s)."
    }
    "status" {
        $v = (Get-ItemProperty -Path $regPath -Name "Enabled" -ErrorAction SilentlyContinue).Enabled
        if ($v -eq 1) { Write-Host "GPS switch: ON" } else { Write-Host "GPS switch: OFF (default)" }
        $ports = [System.IO.Ports.SerialPort]::GetPortNames()
        Write-Host "Available COM ports: $($ports -join ', ')"
    }
    "test" {
        $v = (Get-ItemProperty -Path $regPath -Name "Enabled" -ErrorAction SilentlyContinue).Enabled
        if ($v -ne 1) {
            Write-Warning "GPS switch is currently OFF. Run 'elish-gps.ps1 on' first to power on GNSS."
        }
        $ports = [System.IO.Ports.SerialPort]::GetPortNames()
        Write-Host "Available COM ports: $($ports -join ', ')"
        $portName = $Port
        if (-not $portName) {
            $gpsPort = Get-PnpDevice -Class Ports -Status OK -ErrorAction SilentlyContinue |
                Where-Object { $_.FriendlyName -like "*AG3335*" -or $_.FriendlyName -like "*Elish*" } |
                Select-Object -First 1
            if ($gpsPort -and $gpsPort.FriendlyName -match '\((COM\d+)\)') {
                $portName = $Matches[1]
            } elseif ($ports.Count -gt 0) {
                $portName = $ports[0]
            }
        }
        if (-not $portName) {
            Write-Error "No GPS COM port found. Check Device Manager -> Ports."
            exit 1
        }
        Write-Host "Opening $portName for $Seconds seconds..."
        $sp = New-Object System.IO.Ports.SerialPort $portName, 921600, None, 8, One
        $sp.ReadTimeout = 1000
        $sp.Open()
        $sw = [System.Diagnostics.Stopwatch]::StartNew()
        try {
            while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
                if ($sp.BytesToRead -gt 0) {
                    Write-Host -NoNewline $sp.ReadExisting()
                } else {
                    Start-Sleep -Milliseconds 100
                }
            }
        } finally {
            $sp.Close()
        }
    }
}
