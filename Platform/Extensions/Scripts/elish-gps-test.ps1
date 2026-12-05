# Xiaomi Pad 5 Pro (elish) AG3335 GNSS NMEA Test Script
param(
    [int]$Seconds = 15
)

$ports = [System.IO.Ports.SerialPort]::GetPortNames()
Write-Host "Available COM ports: $($ports -join ', ')"

$gpsPort = Get-PnpDevice -Class Ports -Status OK -ErrorAction SilentlyContinue |
    Where-Object { $_.FriendlyName -like "*AG3335*" -or $_.FriendlyName -like "*Elish*" } |
    Select-Object -First 1

$portName = $null
if ($gpsPort -and $gpsPort.FriendlyName -match '\((COM\d+)\)') {
    $portName = $Matches[1]
} elseif ($ports.Count -gt 0) {
    $portName = $ports[0]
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
