# Sources — 驱动源码总览

本目录包含小米平板 5 Pro 的全部 13 个 Windows 11 ARM64 原生驱动源码工程，每个子目录均自带独立 `.vcxproj` 与 `README.md`。

| 目录 | 功能 | 设备管理器显示名称 |
|---|---|---|
| `elish-audio/` | 8 扬声器音频 (ADSP + MI2S2 + CS35L41) | `Xiaomi Pad 5 Pro 8-Speaker Audio` |
| `elish-backlight/` | 屏幕背光 (KTZ8866) | `Xiaomi Pad 5 Pro Backlight (KTZ8866)` |
| `elish-batt/` | 电池电量计 (PM8150B) | `Xiaomi Pad 5 Pro Battery (PM8150B)` |
| `elish-gps/` | 北斗/GPS 定位 (Airoha AG3335 -> COM) | `Xiaomi Pad 5 Pro Airoha AG3335 GNSS (COM)` |
| `elish-keyboard/` | 小米官方磁吸键盘 | `Xiaomi Pad 5 Pro Magnetic Keyboard Filter` |
| `elish-null/` | 未使用平台设备占位空驱动 | `Xiaomi Pad 5 Pro Unused Platform Device (Null)` |
| `elish-otg/` | Type-C 5V OTG 供电控制 (WDM) | 系统服务 `elish-otg` |
| `elish-pep/` | 电源管理及CPU调频 | `Xiaomi Pad 5 Pro PEP (EPSS DVFS & Power Engine Plugin v3)` |
| `elish-pwr/` | QCA6390 无线射频电源 + 蓝牙 HCI + SMMU | `Xiaomi Pad 5 Pro Wireless & Bluetooth (QCA6390)` |
| `elish-sensors/` | 4 轴传感器 (SLPI + SSC HID) | `Xiaomi Pad 5 Pro SLPI Sensor Hub` |
| `elish-touch/` | 触控屏 (NT36523) | `Xiaomi Pad 5 Pro Touchscreen (NT36523)` |
| `elish-usb-inbox/` | `USB\*` 通用类 ID 的 DriverDatabase 索引 | 根据实际接入设备展示 |
| `elish-torch/` | 后置闪光灯/手电筒 (PM8150L SPMI) | `Xiaomi Pad 5 Pro PM8150L Torch LED` |

