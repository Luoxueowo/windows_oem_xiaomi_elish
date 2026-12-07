# 小米平板 5 Pro (Wi-Fi 版) Windows 11 ARM64 OEM 驱动与 UEFI 项目

本项目为 **小米平板 5 Pro (`M2105K81AC`，Qualcomm Snapdragon 870 / SM8250-AC)** 提供完整的 Windows 11 ARM64 原生驱动源码、Mu-Silicium UEFI 平台配置、原厂配套固件及自动化编译/部署脚本。

本项目当前仅在 `小米平板 5 Pro WiFi (CSOT) 6+128GB Win11.26300.9974` 上真机验证通过。

---

## 仓库目录结构

```text
windows_oem_xiaomi_elish/
├── README.md                              # 项目总览、硬件适配矩阵与技术架构说明
├── Mu-Silicium/                           # Mu-Silicium UEFI 平台包、DTB 与 ACPI DSDT.aml
├── Sources/                               # 13 个独立 WDK ARM64 驱动源码（含硬件拓扑/原理/日志说明）
├── Platform/
│   ├── Drivers/                           # 01–13 按优先级排列的驱动包（含 03_WLAN_QCA6390 与 ElishTestDriverCert.cer）
│   ├── Extensions/
│   │   ├── Firmware/System32_drivers/     # 已配套 ADSP/SLPI/CS35L41/QCA6390_BT/NT36523 原厂固件
│   │   ├── Firmware/persist_sensors/      # 传感器出厂校准数据 (sns_reg.conf) 存放目录
│   │   └── Scripts/                       # 背光控制、OTG 控制、GPS 开关与测试、手电筒控制脚本
│   └── Kona/                              # 01–16 高通 SM8250 通用平台驱动
└── Install/
    ├── README.md                          # 安装说明
    ├── build-all.ps1                      # 电脑端一键批量编译、签名并输出到 Platform\Drivers\
    ├── install-all.ps1                    # 平板端一键安装脚本
    ├── tools/startnet.cmd                 # Windows PE 驱动、固件自动注入脚本
    ├── tools/auto_elish.cmd               # Windows PE 驱动、固件自动注入脚本
    └── tools/unattend.xml                 # Windows 11 OOBE 跳过联网无人值守应答文件
```

---

## 硬件适配矩阵

| 硬件模块 | 状态 | 驱动 / 组件 | 核心技术方案 |
|---|---|---|---|
| **高通平台电源管理 (PEP)** | ✅ 已适配 | `01_elish-pep` (`ACPI\QCOM2519`, `QcPep8250`) | QualcommPEP SM8250 预编译包（每次构建自动重签名） |
| **蓝牙 (Bluetooth)** | ✅ 已适配 | `02_elish-pwr` + `htbtfw20.tlv` | 驱动接管 QUP0 SE6 GENI UART (`0x00998000`) 并挂载 `BthMini` 总线 |
| **Wi-Fi (5GHz / 2.4GHz)** | ✅ 已适配 | `02_elish-pwr` + `03_WLAN_QCA6390` | `02_elish-pwr` 配置供电与 PCIe0 SMMU；`03_WLAN_QCA6390` 已内置专属 `bdwlan.elf` |
| **电池电量计** | ✅ 已适配 | `04_elish-batt` | SPMI 读取 PM8150B Fuel Gauge 电量/电压/电流，支持 `root\wmi` |
| **屏幕背光** | ✅ 已适配 | `05_elish-backlight` + `elish-brightness.ps1` | QUP I2C 控制 KTZ8866 (`0x11`)，支持 `\\.\ElishBacklight` 动态调光与托盘滑块 |
| **触控屏 (250Hz)** | ✅ 已适配 | `06_elish-touch` | QUP0 SE4 GENI SPI (`0x00990000`) 轮询读取 NT36523 并上报 HID（含看门狗内存固件缓存重刷） |
| **官方磁吸键盘与触控板** | 🔄 调试中 | `07_elish-keyboard` | `MI_02`/`MI_03` 持续 IN 轮询 + 32B MCU 查询（6.65s 总线断连待查 ACPI/USB 电源） |
| **8 扬声器音频** | ✅ 已适配 | `08_elish-audio` + `adsp.*` + `cs35l41*` | ADSP PAS 启动（含冷启动自动重试）+ MI2S2 + 8× CS35L41 快速初始化 (`Analog=20 DRE=1`) |
| **四轴传感器** | ✅ 已适配 | `09_elish-sensors` + `slpi.*` | SLPI PAS 启动 + FastRPC + QMI SSC -> Windows HID Sensor Class |
| **北斗 / GPS 定位** | ✅ 已适配 | `10_elish-gps` + `elish-gps.ps1` | QUP0 SE5 GENI UART @ 921600 -> `COMx`（默认关闭省电，支持脚本热启/热关/调试） |
| **USB-C 5V OTG 供电** | ✅ 已适配 | `11_elish-otg` + `elish-otg.ps1` | SPMI 控制 PM8150B `CMD_OTG` (`0x1140`)，带充电器防冲突互锁 |
| **后置闪光灯 / 手电筒** | ✅ 已适配 | `12_elish-torch` + `elish-torch.ps1` | SPMI 控制 PM8150L Flash LED (`0x05D3`)，支持开关/亮度调节 (`ROOT\ELISH_TORCH`) |
| **USB 外设与网络共享** | ✅ 已适配 | `13_elish-usb-inbox` | 收件箱 INF 绑定 Hub / U 盘 / USB HID / Android RNDIS & NCM |
| **设备管理器无感叹号** | ✅ 已适配 | `14_elish-null` | 空驱动匹配 45 个未使用的平台占位 ACPI ID |

---

## 未适配模块与技术难点

| 硬件模块 | 当前状态 | 技术难点与阻塞原因 |
|---|---|---|
| **Adreno 650 GPU (`qcdx`)** | 🔄 下一阶段重点 | UEFI 已提供基础显示输出；3D 加速需适配社区 `qcdx` 驱动并打通 `GPUCC` 时钟、CX GDSC 电源域与 `Adreno SMMU (0x03DA0000)` 上下文映射。 |
| **内置麦克风 (`WCD9380` + `TX_CODEC_DMA`)** | ⏸ 暂缓（已保留进度代码） | `swr2(TX)` 已枚举 `WCD9380 (0x01170223)` 且 `TX_CODEC_DMA_TX_0 (0xB021)` / `ASM_EVT_RD_DONE_V2` 实时出帧已打通；但 `dp1ps=0xff` 导致采样峰值为 `0`，需 Linux 真机 `regmap` 转储参照，当前通过 `ELISH_MIC_BRINGUP=0` 暂缓以免拖慢扬声器启动。 |
| **6A 高功率快充** | ⏸ 暂缓 | PM8150B 默认维持安全的 1.5A 充电；高功率需要额外实现 `SMB5` VBUS 协商与 `bq2597x` 电荷泵温控保护逻辑。 |
| **侧边指纹 (`Goodix GF3626`)** | ⏸ 暂缓 | 指纹 SPI 位于 TrustZone，依赖 `QSEECom` SMC 调用与闭源 `gfenu` TA，且需实现 Windows Hello (WBDI/WBF) 适配器；错误的 SMC/TLMM 操作会触发系统硬重启。 |
| **前后摄像头** | ❌ 未适配 | Windows ARM64 缺少 SM8250 CamSS / ISP / 图像传感器内核驱动框架。 |

---

## 版权与致谢

- [scx110a/xiaomi-elish-driver-pack](https://github.com/scx110a/xiaomi-elish-driver-pack)
- [luckyle7749/elish-alarm](https://github.com/luckyle7749/elish-alarm)
- [nishant713/woa-pipa-v2](https://github.com/nishant713/woa-pipa-v2)
- [Project-Aloha](https://github.com/Project-Aloha)

- 本仓库自研 WDK 驱动源码遵循对应开源协议发布；
- `Platform\Extensions\Firmware\`、`Platform\Drivers\03_WLAN_QCA6390\` 与 `Platform\Kona\` 中的原厂固件与预编译驱动版权均归 **Qualcomm Technologies, Inc.**、**Cirrus Logic, Inc.**、**Novatek Microelectronics Corp.** 与 **Xiaomi Corporation** 等各自上游厂商所有。
