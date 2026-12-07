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
- **快充档位切换与状态脚本**：
  ```powershell
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-batt.ps1" status   # 查看档位与实时电压/电流/功率(W)/温度
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-batt.ps1" 15w      # 默认安全 15W (3.0A)
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-batt.ps1" 18w      # 18W 档 (3.5A FCC)
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-batt.ps1" off      # 回退 1.5A 出厂限流
  ```
- **验证命令**：
  ```powershell
  Get-CimInstance Win32_Battery | Format-List Name, EstimatedChargeRemaining, DesignVoltage, BatteryStatus
  ```

## 5. 已知问题与注意事项
- **PM8150B 15W–18W 档位快充与温控保护**：检测到 `DCP`/`CDP`/`QC` 充电器（`APSD 0x1307`）时自动将 `USBIN_CURRENT_LIMIT_CFG (0x1370)` 与 `FAST_CHARGE_CURRENT_CFG (0x1061)` 提升至 `3.0A`（`15W` 档），并随电池温度自动阶梯降流（`>40°C` 降至 `2.0A`，`>43°C` 或 `<5°C` 回退 `1.5A`）。
- 可通过 `HKLM\SYSTEM\CurrentControlSet\Services\elishbatt\Parameters\FastCharge`（`REG_DWORD`）切换档位：`0`=关闭（维持 `1.5A`）、`1`=默认安全 `15W`（`3.0A`）、`2`=`18W`（`3.5A` FCC）；67W 电荷泵 `bq2597x` 暂未开启。

## 6. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-batt; msbuild elishbatt.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; Copy-Item ARM64\Release\elishbatt.sys ARM64\Release\elishbatt\ -Force; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elishbatt\elishbatt.cat
```

## 7. 平板端远程安装示例
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-batt\ARM64\Release\elishbatt\elishbatt.inf" /install
```
