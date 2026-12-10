# Xiaomi Pad 5 Pro (elish) PM8150B Fast-Charge Mode & Live Battery Telemetry Script
param(
    [ValidateSet("status", "off", "15w", "18w", "curve", "pps")]
    [string]$Mode = "status",
    [switch]$NoRestart
)

$regPath = "HKLM:\SYSTEM\CurrentControlSet\Services\elishbatt\Parameters"

function Restart-BattDevice {
    $dev = Get-PnpDevice -InstanceId "ELISH\PM8150B_BATT*" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($dev) {
        Write-Host "Restarting $($dev.InstanceId) to apply immediately..." -ForegroundColor Cyan
        pnputil /restart-device $dev.InstanceId | Out-Null
    }
}

function Get-LiveBatteryTelemetry {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public class BattProbe {
    [StructLayout(LayoutKind.Sequential)]
    public struct SP_DEVICE_INTERFACE_DATA {
        public uint cbSize;
        public Guid InterfaceClassGuid;
        public uint Flags;
        public IntPtr Reserved;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct BATTERY_WAIT_STATUS {
        public uint BatteryTag;
        public uint Timeout;
        public uint PowerState;
        public uint LowCapacity;
        public uint HighCapacity;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct BATTERY_STATUS {
        public uint PowerState;
        public uint Capacity;
        public uint Voltage;
        public int Rate;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct BATTERY_QUERY_INFORMATION {
        public uint BatteryTag;
        public int InformationLevel;
        public int AtRate;
    }

    [DllImport("setupapi.dll", SetLastError = true)]
    static extern IntPtr SetupDiGetClassDevs(ref Guid ClassGuid, IntPtr Enumerator, IntPtr hwndParent, uint Flags);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiEnumDeviceInterfaces(IntPtr DeviceInfoSet, IntPtr DeviceInfoData, ref Guid InterfaceClassGuid, uint MemberIndex, ref SP_DEVICE_INTERFACE_DATA DeviceInterfaceData);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiGetDeviceInterfaceDetail(IntPtr DeviceInfoSet, ref SP_DEVICE_INTERFACE_DATA DeviceInterfaceData, IntPtr DetailData, uint DetailSize, out uint RequiredSize, IntPtr DevInfoData);
    [DllImport("setupapi.dll")]
    static extern bool SetupDiDestroyDeviceInfoList(IntPtr DeviceInfoSet);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern IntPtr CreateFile(string lpFileName, uint dwDesiredAccess, uint dwShareMode, IntPtr lpSecurityAttributes, uint dwCreationDisposition, uint dwFlagsAndAttributes, IntPtr hTemplateFile);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool DeviceIoControl(IntPtr hDevice, uint dwIoControlCode, IntPtr lpInBuffer, uint nInBufferSize, IntPtr lpOutBuffer, uint nOutBufferSize, out uint lpBytesReturned, IntPtr lpOverlapped);
    [DllImport("kernel32.dll")]
    static extern bool CloseHandle(IntPtr hObject);

    public static bool Read(out uint powerState, out uint capMwh, out uint mv, out int rateMw, out int tempDeciC) {
        powerState = 0; capMwh = 0; mv = 0; rateMw = 0; tempDeciC = 0;
        Guid g = new Guid("72631E54-78A4-11D0-BCF7-00AA00B7B32A");
        IntPtr set = SetupDiGetClassDevs(ref g, IntPtr.Zero, IntPtr.Zero, 0x12);
        if (set == new IntPtr(-1)) return false;
        try {
            SP_DEVICE_INTERFACE_DATA did = new SP_DEVICE_INTERFACE_DATA();
            did.cbSize = (uint)Marshal.SizeOf(typeof(SP_DEVICE_INTERFACE_DATA));
            if (!SetupDiEnumDeviceInterfaces(set, IntPtr.Zero, ref g, 0, ref did)) return false;
            uint req = 0;
            SetupDiGetDeviceInterfaceDetail(set, ref did, IntPtr.Zero, 0, out req, IntPtr.Zero);
            if (req == 0) return false;
            IntPtr det = Marshal.AllocHGlobal((int)req);
            try {
                Marshal.WriteInt32(det, IntPtr.Size == 8 ? 8 : 6);
                if (!SetupDiGetDeviceInterfaceDetail(set, ref did, det, req, out req, IntPtr.Zero)) return false;
                string path = Marshal.PtrToStringUni(new IntPtr(det.ToInt64() + 4));
                IntPtr h = CreateFile(path, 0xC0000000u, 3u, IntPtr.Zero, 3u, 0, IntPtr.Zero);
                if (h == new IntPtr(-1)) return false;
                try {
                    uint ret = 0, tag = 0;
                    IntPtr pZero = Marshal.AllocHGlobal(4);
                    IntPtr pTag = Marshal.AllocHGlobal(4);
                    Marshal.WriteInt32(pZero, 0);
                    bool okTag = DeviceIoControl(h, 0x294040u, pZero, 4, pTag, 4, out ret, IntPtr.Zero);
                    if (okTag) tag = (uint)Marshal.ReadInt32(pTag);
                    Marshal.FreeHGlobal(pZero); Marshal.FreeHGlobal(pTag);
                    if (!okTag || tag == 0) return false;

                    BATTERY_WAIT_STATUS ws = new BATTERY_WAIT_STATUS(); ws.BatteryTag = tag;
                    IntPtr pWs = Marshal.AllocHGlobal(Marshal.SizeOf(ws));
                    IntPtr pSt = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(BATTERY_STATUS)));
                    Marshal.StructureToPtr(ws, pWs, false);
                    bool okSt = DeviceIoControl(h, 0x29404Cu, pWs, (uint)Marshal.SizeOf(ws), pSt, (uint)Marshal.SizeOf(typeof(BATTERY_STATUS)), out ret, IntPtr.Zero);
                    if (okSt) {
                        BATTERY_STATUS st = (BATTERY_STATUS)Marshal.PtrToStructure(pSt, typeof(BATTERY_STATUS));
                        powerState = st.PowerState; capMwh = st.Capacity; mv = st.Voltage; rateMw = st.Rate;
                    }
                    Marshal.FreeHGlobal(pWs); Marshal.FreeHGlobal(pSt);

                    BATTERY_QUERY_INFORMATION qi = new BATTERY_QUERY_INFORMATION(); qi.BatteryTag = tag; qi.InformationLevel = 2;
                    IntPtr pQi = Marshal.AllocHGlobal(Marshal.SizeOf(qi));
                    IntPtr pTmp = Marshal.AllocHGlobal(4);
                    Marshal.StructureToPtr(qi, pQi, false);
                    if (DeviceIoControl(h, 0x294044u, pQi, (uint)Marshal.SizeOf(qi), pTmp, 4, out ret, IntPtr.Zero)) {
                        int tk = Marshal.ReadInt32(pTmp);
                        tempDeciC = tk - 2731;
                    }
                    Marshal.FreeHGlobal(pQi); Marshal.FreeHGlobal(pTmp);
                    return okSt;
                } finally { CloseHandle(h); }
            } finally { Marshal.FreeHGlobal(det); }
        } finally { SetupDiDestroyDeviceInfoList(set); }
    }
}
'@ -ErrorAction SilentlyContinue

    [uint32]$ps = 0; [uint32]$cap = 0; [uint32]$mv = 0; [int32]$rate = 0; [int32]$temp = 0
    if ([BattProbe]::Read([ref]$ps, [ref]$cap, [ref]$mv, [ref]$rate, [ref]$temp)) {
        $stateStr = if (($ps -band 4) -ne 0) { "Charging" } elseif (($ps -band 2) -ne 0) { "Discharging" } elseif (($ps -band 1) -ne 0) { "AC Online (Idle)" } else { "Unknown" }
        $ma = if ($mv -gt 0) { [math]::Round($rate * 1000.0 / $mv) } else { 0 }
        $watts = [math]::Round($rate / 1000.0, 2)
        $tempC = [math]::Round($temp / 10.0, 1)
        $soc = (Get-CimInstance Win32_Battery -ErrorAction SilentlyContinue | Select-Object -First 1).EstimatedChargeRemaining
        [PSCustomObject]@{
            SOC_Percent = $soc
            State       = $stateStr
            Voltage_mV  = $mv
            Current_mA  = $ma
            Power_W     = $watts
            Power_mW    = $rate
            Capacity_mWh= $cap
            Temp_C      = $tempC
        } | Format-List
    } else {
        Get-CimInstance Win32_Battery -ErrorAction SilentlyContinue |
            Format-List Name, EstimatedChargeRemaining, DesignVoltage, BatteryStatus
    }
}

switch ($Mode) {
    "off" {
        New-Item -Path $regPath -Force | Out-Null
        Set-ItemProperty -Path $regPath -Name "FastCharge" -Value 0 -Type DWord
        Write-Host "FastCharge set to 0 (stock 1.5A / ~7.5W)." -ForegroundColor Yellow
        if (-not $NoRestart) { Restart-BattDevice }
    }
    "15w" {
        New-Item -Path $regPath -Force | Out-Null
        Set-ItemProperty -Path $regPath -Name "FastCharge" -Value 1 -Type DWord
        Write-Host "FastCharge set to 1 (safe 15W / 3.0A)." -ForegroundColor Green
        if (-not $NoRestart) { Restart-BattDevice }
    }
    "18w" {
        New-Item -Path $regPath -Force | Out-Null
        Set-ItemProperty -Path $regPath -Name "FastCharge" -Value 2 -Type DWord
        Write-Host "FastCharge set to 2 (18W / 3.5A FCC, 3.0A ICL)." -ForegroundColor Green
        if (-not $NoRestart) { Restart-BattDevice }
    }
    { $_ -in @("curve", "pps") } {
        New-Item -Path $regPath -Force | Out-Null
        Set-ItemProperty -Path $regPath -Name "FastCharge" -Value 3 -Type DWord
        Write-Host "FastCharge set to 3 (SOC/Thermal Curve + 11V PPS + Dual bq25970)." -ForegroundColor Green
        if (-not $NoRestart) { Restart-BattDevice }
    }
    "status" {
        $v = (Get-ItemProperty -Path $regPath -Name "FastCharge" -ErrorAction SilentlyContinue).FastCharge
        $desc = switch ($v) {
            0 { "0 (OFF - stock 1.5A)" }
            2 { "2 (18W - 3.5A FCC)" }
            3 { "3 (SOC/Thermal Curve + 11V PPS + Dual bq25970)" }
            default { "1 (Default Safe 15W - 3.0A)" }
        }
        Write-Host "FastCharge Mode: $desc" -ForegroundColor Cyan
        Get-LiveBatteryTelemetry
    }
}
