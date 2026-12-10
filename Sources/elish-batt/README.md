# elish-batt — Xiaomi Pad 5 Pro 双电芯电量计与快充驱动

## 1. 概述
本驱动优先通过 TLMM Bit-Bang I2C 直接读取两颗 **TI `bq27z561` 电量计**（双电芯真实电压、电流、功率、容量、温度与循环次数），并结合 **PM8150B**（SPMI `SID 2`）完成充电状态同步与 SMB5 快充控制；若 I2C 不可达则自动回退到 PM8150B FG。

## 2. 硬件拓扑
- **硬件 ID**：`ELISH\PM8150B_BATT`
- **双电芯电量计 (`bq27z561` @ `0x55`)**：
  - Cell 0：QUP0 SE0 (`0x00980000`) -> `GPIO 28` (SDA) / `GPIO 29` (SCL)（TLMM North）
  - Cell 1：QUP1 SE5 (`0x00A94000`) -> `GPIO 36` (SDA) / `GPIO 37` (SCL)（TLMM South）
- **双电荷泵 (`bq25970` @ `0x65` / `0x66`)**：
  - QUP2 SE1 (`0x00884000`) -> `GPIO 44` (SDA) / `GPIO 45` (SCL)（TLMM South），`FastCharge=3` 下自动初始化 OVP/OCP/ADC 并在 11V PPS (`VBUS ≥ 6.5V`, `SOC < 96%`, `Temp < 41.5°C`) 开启并联直充
- **SPMI 总线**：PMIC Arbiter v5（Core `0x0C440000`、Observer `0x0E600000`），目标为 `PM8150B` (`SID 2`) Charger (`0x1000`) / USBIN (`0x1300`) / Type-C (`0x1500`) / PDPHY (`0x1700`, 11V PPS Sink 协商与 7s Keep-Alive) / FG 回退 (`0x4000`)

## 3. 实现原理
- **双电芯精确统计**：同步读取 `bq27z561-0` 与 `bq27z561-1` 的 `0x06` (Temp)、`0x08` (Volt)、`0x10` (RC)、`0x12` (FCC)、`0x14` (AverageCurrent)、`0x2A` (CycleCount)、`0x2C` (SOC)，真实总功率按 `sum(I_cell * V_cell)` 计算（`mW`），温度取两芯最大值，设计容量对齐 `elish.dtb`（`33,200 mWh`）。
- **拔线状态修正**：对齐 Linux `0016-bq27xxx-discharging-status` 补丁，当电流方向为放电（`chgMa < -5`）或离线时优先上报 `BATTERY_DISCHARGING`，避免满电拔线后因 `FC` 标志锁存误报充电中。
- **快充策略**：
  - `FastCharge = 0`：关闭（1.5A）
  - `FastCharge = 1`：默认安全 15W（3.0A ICL / 3.0A FCC）
  - `FastCharge = 2`：18W 档（3.0A ICL / 3.5A FCC）
  - `FastCharge = 3`（`curve` / `pps`）：对齐 Linux `0010`–`0013` 的 SOC + 温度分段限流曲线，并启用 `PM8150B PDPHY (@0x1700)` 11V PPS Sink 协商（≤7s Keep-Alive + SMB5 `ICL=3A` 刷新）与双 `bq25970`（`0x65/0x66`）并联直充（`SOC < 96%`、`Temp < 41.5°C`、`VBUS ≥ 6.5V`）。

## 4. 日志路径与调试方法
- **内核日志**：`DebugView` 过滤 `elishbatt:`（开机可观察 `bq27z561` 双芯读数与 `bq2597x(0x65=...,0x66=...)` 探测结果）。
- **快充档位切换与状态脚本**：
  ```powershell
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-batt.ps1" status   # 查看档位与实时电压/电流/功率(W)/温度
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-batt.ps1" 15w      # 默认安全 15W (3.0A)
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-batt.ps1" 18w      # 18W 档 (3.5A FCC)
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-batt.ps1" curve    # PPS 11V双电芯快充
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-batt.ps1" off      # 回退 1.5A 出厂限流
  ```
- **验证命令**：
  ```powershell
  Get-CimInstance Win32_Battery | Format-List Name, EstimatedChargeRemaining, DesignVoltage, BatteryStatus
  ```

## 5. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-batt; msbuild elishbatt.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; Copy-Item ARM64\Release\elishbatt.sys ARM64\Release\elishbatt\ -Force; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elishbatt\elishbatt.cat
```

## 6. 平板端远程安装示例
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-batt\ARM64\Release\elishbatt\elishbatt.inf" /install
```
