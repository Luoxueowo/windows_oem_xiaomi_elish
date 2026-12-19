# Platform\Extensions\Scripts — 实用控制与测试脚本

| 脚本文件 | 用途 | 运行示例（平板端） |
|---|---|---|
| `elish-brightness.ps1` | KTZ8866 屏幕亮度控制与系统托盘滑块 | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-brightness.ps1" -Tray` |
| `elish-otg.ps1` | 查看/切换 USB-C 5V OTG 自动检测模式与状态（`status`/`auto`/`manual`/`on`/`off`） | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-otg.ps1" status` |
| `elish-gps.ps1` | 控制 GNSS 默认关闭/热启开关及串口 NMEA 测试 | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-gps.ps1" on` |
| `elish-torch.ps1` | 控制后置闪光灯/手电筒开关与亮度 | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-torch.ps1" on` |
| `elish-batt.ps1` | 切换 PM8150B 充电功率档位并查看实时电压/电流/功率/温度（`off`/`15w`/`18w`/`status`） | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-batt.ps1" status` |
| `elish-ab-slot.ps1` | 查看 UFS `boot_a`/`boot_b` 状态并标记 `successful_boot=1`，防止连续重启后回退 `boot_a` 或进 `fastboot` | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-ab-slot.ps1" -MarkSuccessful` |

| `elish-gpu.ps1` | 查看 `16_elish-rgpu` / `ROOT\ELISHGPU`、BasicDisplay 启动模式及 Display/Monitor PnP 列表；切换实验性显示/日志开关（`status`/`display-on`/`display-off`/`debug-on`/`debug-off`） | `powershell -ExecutionPolicy Bypass -File "C:\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-gpu.ps1" status` |
| `Collect-ElishGpuDiag.ps1` | 一次性只读采集 ROOT KMD PDO、ACPI GPU/SMMU PnP/WMI 资源关联、系统 RAM 边界、驱动状态、KMD/GMU/UMD 日志和 SetupAPI 记录；自动输出 ZIP | `powershell -ExecutionPolicy Bypass -File .\Collect-ElishGpuDiag.ps1` |

## `elish-ab-slot.ps1` 使用说明
- **仅查看当前槽位状态（只读，不写入磁盘）**：
  ```powershell
  powershell -ExecutionPolicy Bypass -File .\elish-ab-slot.ps1
  ```
- **标记当前活动槽位为启动成功（需管理员权限，一次生效）**：
  ```powershell
  powershell -ExecutionPolicy Bypass -File .\elish-ab-slot.ps1 -MarkSuccessful
  ```
- 如需手动指定槽位，可追加 `-Slot a` 或 `-Slot b`。脚本会先校验主/备 GPT Header 与分区表 CRC32，仅更新 `boot_a`/`boot_b` 的 `successful_boot`（Bit 54）并同步重算主/备 GPT CRC32。
