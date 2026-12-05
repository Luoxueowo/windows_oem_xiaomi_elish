# elish-batt — Xiaomi Pad 5 Pro Battery (PM8150B)

## 1. 概述
本驱动通过 SPMI 总线读取 **PM8150B** 电量计（Fuel Gauge Gen4）实时电池参数，向 Windows 电池类驱动（`battc.sys`）及 `root\wmi` 上报电量百分比、电压、电流、充放电状态与功率。

## 2. 硬件拓扑
- **硬件 ID**：`ELISH\PM8150B_BATT`
- **SPMI 总线**：PMIC Arbiter v5（Core `0x0C440000`、Observer `0x0E600000`），目标为 `PM8150B` (`SID 2`)
- **关键寄存器**：FG (`0x4009` MSOC, `0x41A0` VBAT, `0x41A2` IBAT, `0x4288` Temp)、Charger (`0x1006`, `0x110B`, `0x1506`)

## 3. 实现原理
通过 SPMI Observer 通道周期性读取 FG 的原始 ADC 数据并按高通换算系数转为毫伏 (`mV`)、毫安 (`mA`) 与毫瓦 (`mW`)，填充 `BATTERY_STATUS` 结构上报给 Windows 任务栏电量图标与 `WMI BatteryStatus`。

## 4. 日志路径与调试方法
- **内核日志**：`DebugView` 过滤 `elishbatt:`。
- **验证命令**：
  ```powershell
  Get-WmiObject -Namespace root\wmi -Class BatteryStatus | Format-List RemainingCapacity, Voltage, ChargeRate, DischargeRate, Charging, Discharging
  ```

## 5. 已知问题与注意事项
- 当前 PM8150B 充电电流维持出厂安全的 `1.5A` 上限；更高功率快充需额外适配电荷泵协议协商。

## 6. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-batt; msbuild elishbatt.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; Copy-Item ARM64\Release\elishbatt.sys ARM64\Release\elishbatt\ -Force; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elishbatt\elishbatt.cat
```

## 7. 平板端远程安装示例
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-batt\ARM64\Release\elishbatt\elishbatt.inf" /install
```
