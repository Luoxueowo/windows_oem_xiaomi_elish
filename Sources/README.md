# Sources — 驱动源码总览

本目录包含小米平板 5 Pro 的 16 个自研驱动源码工程及各自的说明。

| 目录 | 功能 | 设备管理器显示名称 |
|---|---|---|
| `elish-audio/` | 8 扬声器 + 内置麦克风 (ADSP + CS35L41 + WCD9380) | `Xiaomi Pad 5 Pro 8-Speaker Audio` |
| `elish-backlight/` | 屏幕背光与电源键锁屏 (KTZ8866 + VHF) | `Xiaomi Pad 5 Pro Backlight (KTZ8866)` |
| `elish-batt/` | 电池电量计 (PM8150B) | `Xiaomi Pad 5 Pro Battery (PM8150B)` |
| `elish-gps/` | 北斗/GPS 定位 (Airoha AG3335 -> COM) | `Xiaomi Pad 5 Pro Airoha AG3335 GNSS (COM)` |
| `elish-keyboard/` | 小米官方磁吸键盘 | `Xiaomi Pad 5 Pro Magnetic Keyboard Filter` |
| `elish-null/` | 未使用平台设备占位空驱动 | `Xiaomi Pad 5 Pro Unused Platform Device (Null)` |
| `elish-otg/` | Type-C 自动热插拔检测与 5V OTG 供电控制 (WDM) | 系统服务 `elish-otg` |
| `elish-pep/` | 电源管理 | `Qualcomm Power Engine Plug-in Device (SM8250)` |
| `elish-pwr/` | QCA6390 无线射频电源 + 蓝牙 HCI + SMMU | `Xiaomi Pad 5 Pro Wireless & Bluetooth (QCA6390)` |
| `elish-sensors/` | 传感器中枢 (SLPI + SSC HID，加速度/陀螺仪/磁力计/光感) | `Xiaomi Pad 5 Pro SLPI Sensor Hub` |
| `elish-touch/` | 触控屏 (NT36523) | `Xiaomi Pad 5 Pro Touchscreen (NT36523)` |
| `elish-usb-inbox/` | `USB\*` 通用类 ID 的 DriverDatabase 索引 | 根据实际接入设备展示 |
| `elish-torch/` | 后置闪光灯/手电筒 (PM8150L SPMI) | `Xiaomi Pad 5 Pro PM8150L Torch LED` |
| `elish-rtc/` | PM8150 硬件 RTC 开机校时与自动偏移学习 (WDM) | 系统服务 `elish-rtc` |
| `elish-rgpu/` | Adreno 650 WDDM KMD + DXVK D3D11 UMD + Mesa Turnip Vulkan ICD | `Qualcomm Adreno 650 (elish)` (`ROOT\ELISHGPU`) |
| `elish-venus/` | Venus（IRIS2 / HFI v6xx）硬件视频解码驱动（ARM64 / WDM） | `Xiaomi Pad 5 Pro Venus Video Decoder` (`ROOT\ELISHVENUS`) |

构建入口和 Windows 原生工具链要求见 [`elish-rgpu/README.md`](elish-rgpu/README.md)。`elish-rgpu\build-mesa.ps1` 默认构建 ARM64/x64/x86 的 DXVK D3D11 UMD 与 Turnip Vulkan ICD 共六个 DLL；可通过 `build-all.ps1 -BuildMesa -MesaComponents DXVK|Turnip` 只重编一个用户态组件，并保留另一个组件的产物和构建缓存。

