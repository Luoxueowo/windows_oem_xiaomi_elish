# elish-pep — Xiaomi Pad 5 Pro SM8250 专属 PoFx PEP 驱动 (EPSS 全核调频 + TSENS 温控)

## 1. 概述
本驱动为小米平板 5 Pro (`elish`，SM8250-AC / 骁龙 870) 提供原生 **Windows PoFx Power Engine Plugin (PEP)**。由于高通通用包中的 `qcpep8250.sys` 缺少 SM8250 EPSS CPU 调频表，Windows 默认会将超大核锁定在 `844.8 MHz`；`elish-pep` 通过 Boot-Start (`StartType=0`, `LoadOrderGroup=Base`) 在内核初始化处理器之前注册 `PoFxRegisterPluginEx`，完整解锁三簇 CPU 动态调频与温控限频。

## 2. 硬件拓扑与 ACPI 节点
- **ACPI 节点**：`ACPI\ELIS0002`（`\_SB.EPEP`，由 `Mu-Silicium\Silicium-ACPI\Platforms\Xiaomi\elish\elish-pep.aml` 提供）
- **CPU EPSS MMIO**：Silver (`0x18591000`, 300–1804.8 MHz)、Gold (`0x18592000`, 710.4–2419.2 MHz)、Prime (`0x18593000`, 844.8–3187.2 MHz)
- **TSENS0 温度传感器**：`0x0C263000`（传感器 1–15 用于分簇与整机温控）
- **管理对象**：`\_SB.CPU0..CPU7`（PPM 性能状态与反馈计数器）及白名单设备 `\_SB.UCP0`（DPM，消除 USB-C 连接器 Code 10）

## 3. 实现原理与安全机制
- **`PepMode` 位掩码控制**（已实机验证，INF 默认开启 `0x1F`）：
  - `0x01` (V2)：DPM 白名单设备电源管理
  - `0x02` (R1)：只读探测 EPSS 状态寄存器
  - `0x04` (R2)：只读校验 EPSS LUT/VLUT 与 TSENS 传感器
  - `0x08` (E1)：接管 `CPU0..CPU7` PPM
  - `0x10` (E2)：启用 P-State 调频（仅写 LUT 行索引 `+0x320`，不修改电压/LMh/PLL）
- **多层安全保护**：
  - `Enable = 0`（总开关）：`DriverEntry` 立即返回，不映射任何 MMIO、不注册 PoFx；
  - **Fail-Safe 熔断**：加载前先读取安全基线索引；若 TSENS 连续 3 次异常、LUT 校验失败或发生异常，立即恢复安全索引并锁定；
  - **阶梯滞回温控**：`PepTempSoft = 850` (85.0℃) 降档至安全频率，`PepTempHard = 950` (95.0℃) 降至最低档。

## 4. 日志路径与调试方法
- **运行状态与遥测**：写入设备硬件注册表项 `HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\ELIS0002\0\Device Parameters` 下的 `Pep_*` 键值（如 `Pep_Build`、`Pep_E2On`、`Pep_FailSafe`、`Pep_ThrRing`）。
- **紧急回退（离线或命令行）**：将 `HKLM\SYSTEM\CurrentControlSet\Services\elishpep\Parameters\Enable` 设为 `0` 并重启即可彻底禁用。

## 5. 注意事项（同类 SM8250 机型移植参考）
- **必须携带嵌入签名**：`StartType=0` 的启动驱动在开机阶段由 `winload` 校验 `.sys` 文件自身的嵌入签名（仅 `.cat` 目录签名不够），`Install\build-all.ps1` 已自动执行 `.sys` 嵌入签名；
- **替换或更新后需重启**：Windows PoFx 不支持运行时注销 PEP，安装或更新 `elishpep.sys` 后必须重启生效；
- 同类 SM8250/SM8250-AC 机型移植时，若 EPSS/TSENS0 基址一致，可直接复用；若只需修改默认上限，调整 INF 中的 `PepMaxIdx`（当前 `10, 0b, 0a` 对应 Silver/Gold/Prime 最高档索引）即可。

## 6. 在源码目录单独编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-pep
msbuild elishpep.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=false
signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elishpep.sys
```
