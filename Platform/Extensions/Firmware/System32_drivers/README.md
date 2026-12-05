# System32_drivers — 原厂固件包（已随仓库配套）

本目录已按 Windows 目标路径结构直接配套了小米平板 5 Pro 所需的公开原厂固件文件。执行 `Install\install-all.ps1` 时会自动将本目录内容完整复制到平板的 `C:\Windows\System32\drivers\`。

> **说明**：QCA6390 Wi-Fi 射频调频固件 (`bdwlan.elf` 等) 已直接内置于 `Platform\Drivers\03_WLAN_QCA6390\` 驱动包中，安装无线网卡驱动时会自动由 `.inf` 部署，无需再手动复制或运行 `install-bdf.bat`。

## 包含内容

| 子目录/文件 | 用途 | 对应驱动 |
|---|---|---|
| `elish-audio\adsp.mdt` + `adsp.b00..b18` + `*.jsn` | Qualcomm ADSP Hexagon DSP 固件 | `elish-audio` |
| `elish-audio\cs35l41-dsp1-spk-prot*.wmfw/.bin` | Cirrus Logic CS35L41 8 扬声器功放保护/调音固件 | `elish-audio` |
| `elish-sensors\slpi.mdt` + `slpi.b00..b20` + `*.jsn` | Qualcomm SLPI 传感器 DSP 固件 | `elish-sensors` |
| `htbtfw20.tlv`、`htnv20.bin` | Qualcomm QCA6390 蓝牙固件与 NVM 参数 | `elish-pwr` |
| `novatek_nt36523_fw01.bin`、`fw02.bin` | Novatek NT36523 触控固件 (CSOT / BOE) | `elish-touch` |

## 版权声明

本目录内所有二进制固件文件均归各自上游厂商所有：**Qualcomm Technologies, Inc.**、**Cirrus Logic, Inc.**、**Novatek Microelectronics Corp.** 与 **Xiaomi Corporation**。仅用于小米平板 5 Pro 设备运行 Windows 11 ARM64 时的硬件功能恢复。
