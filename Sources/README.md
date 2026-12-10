# Sources — 驱动源码总览

本目录包含小米平板 5 Pro 的全部 13 个自研驱动源码工程及 `elish-pep` 上游说明，每个子目录均自带独立 `.vcxproj` 与 `README.md`。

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
| `elish-gpu/` | Adreno 650 GPU 解耦上电、SMMU/GMU 探测与 `a650_zap` 鉴权 (WDM) | 系统服务 `elish-gpu` |
| `elish-rgpu/` | Adreno 650 WDDM 2.0 解耦渲染与显示驱动 (KMD) | `Qualcomm Adreno 650 (elish)` (`ROOT\ELISHGPU`) |
