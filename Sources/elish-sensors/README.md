# elish-sensors — Xiaomi Pad 5 Pro SLPI Sensor Hub

## 1. 概述
本驱动负责在 Windows 11 ARM64 上拉起高通 SLPI（Sensor Low Power Island）协处理器，通过 FastRPC 与 QMI SSC 协议订阅传感器数据，并将四轴传感器（加速度计、陀螺仪、磁力计、环境光传感器）接入 Windows 标准 HID Sensor Class，实现自动旋转、指南针与自动亮度所需的传感器数据供给。

## 2. 硬件拓扑
- **ACPI 节点**：`ACPI\ELIS0009`
- **DSP 子系统**：Qualcomm SLPI（PAS ID `0x14`，加载 `slpi.mdt` + `slpi.b00`~`slpi.b20`）
- **隔离与内存**：APPS SMMU (`0x15000000`) 配置 SDSP FastRPC 上下文映射；SMEM + GLINK (`fastrpc-apps-dsp`)
- **支持的传感器**：
  - 加速度计 (`accel`)
  - 陀螺仪 (`gyro`)
  - 磁力计 (`mag`)
  - 环境光 (`ambient_light`)
- **固件与校准依赖**：
  - `C:\Windows\System32\drivers\elish-sensors\slpi.*`
  - `C:\Windows\System32\drivers\elish-sensors\persist_sensors\sns_reg.conf` 及 `registry\` 校准目录

## 3. 实现原理
1. **SLPI 拉起与 SMMU 映射**：通过 PAS SMC 鉴权并启动 SLPI，同时在 APPS SMMU 中为 SDSP 分配并配置旁路上下文，避免 FastRPC DMA 访问触发页面故障。
2. **FastRPC 反向服务**：在内核态实现 SLPI 所需的 POSIX 文件系统反向调用（`/persist/sensors`、`/vendor/etc/sensors/sns_reg_config` 映射为 `persist_sensors\sns_reg.conf`），支持 `fwrite`/`ftruncate`/`frename` 持久化传感器注册表。
3. **QMI SSC 订阅**：向 SLPI `sns_client_api_v01` 查询四类传感器的 SUID（带自动重试），注册 50Hz/按需数据流监听。
4. **Windows HID 注入**：通过 `VHF`（Virtual HID Framework）将四类传感器打包为标准 HID Sensor Usage Page (`0x20`) 报告提交给 Windows 传感器服务。

## 4. 日志路径与调试方法
- **内核日志**：通过 `DebugView` 观察关键日志（`slpi:`、`fastrpc:`、`qmi:`、`hid:`），正常启动后会看到四类传感器均输出 `got=1` 且写入状态 `st=0x0`。
- **验证方法**：打开 Windows 设置 → 显示 → 确认“旋转锁定”开关正常出现，或使用传感器测试工具查看实时数值。

## 5. 已知问题与注意事项
- **必须有 `sns_reg.conf`**：若缺少 `persist_sensors\sns_reg.conf` 或文件不可写，SLPI 传感器注册表初始化会缓慢或部分传感器无法找到 SUID。
- **极小概率 PD 卡死**：SLPI 用户态 PD 在多次快速热重启后极少数情况下可能无响应，完整重启平板即可恢复。

## 6. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-sensors; msbuild elish-sensors.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; Copy-Item ARM64\Release\elish-sensors.sys ARM64\Release\elish-sensors\ -Force; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elish-sensors\elish-sensors.cat
```

## 7. 平板端远程安装示例
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-sensors\ARM64\Release\elish-sensors\elish-sensors.inf" /install
```
