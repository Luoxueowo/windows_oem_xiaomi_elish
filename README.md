# 小米平板 5 Pro (Wi-Fi 版) Windows 11 ARM64 OEM 驱动与 UEFI 项目

本项目为 **小米平板 5 Pro (`M2105K81AC`，Qualcomm Snapdragon 870 / SM8250-AC)** 提供完整的 Windows 11 ARM64 原生驱动源码、Mu-Silicium UEFI 平台配置、原厂配套固件及自动化编译/部署脚本。

本项目当前仅在 `小米平板 5 Pro WiFi (CSOT) 6+128GB Win11.26300.9974` 上真机验证通过。

---

## 仓库目录结构

```text
windows_oem_xiaomi_elish/
├── README.md                              # 项目总览、硬件适配矩阵与技术架构说明
├── Mu-Silicium/                           # Mu-Silicium UEFI 平台包、DTB 与 ACPI DSDT.aml
├── Sources/                               # 16 个独立 WDK ARM64 驱动源码（含硬件拓扑/原理/日志说明）
├── Platform/
│   ├── Drivers/                           # 01–17 按优先级排列的驱动包（含 03_WLAN_QCA6390 与 ElishTestDriverCert.cer）
│   ├── Extensions/
│   │   ├── Firmware/System32_drivers/     # 已配套 ADSP/SLPI/CS35L41/QCA6390_BT/NT36523 原厂固件
│   │   └── Scripts/                       # 背光、电池、OTG、GPS、手电筒、GPU 与 A/B 槽位脚本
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
| **双电芯电量计与快充** | ✅ 已适配 | `04_elish-batt` + `elish-batt.ps1` | SPMI 读取 PM8150B 电量/电压/电流，支持 15W–18W SMB5 PPS 11V快充与温控降流 |
| **屏幕背光与电源键锁屏** | ✅ 已适配 | `05_elish-backlight` + `elish-brightness.ps1` | QUP I2C 控制 KTZ8866 (`0x11`)，支持动态调光、SPMI PON 电源键短按息屏/亮屏及 VHF 内核态 `Win+L` 锁屏联动 |
| **触控屏 (250Hz)** | ✅ 已适配 | `06_elish-touch` | QUP0 SE4 GENI SPI (`0x00990000`) 轮询读取 NT36523 并上报 HID（含看门狗内存固件缓存重刷） |
| **官方磁吸键盘** | ✅ 已适配 | `07_elish-keyboard` | 配置 `LPASS LPI GPIO 9` (`0x033C9000`) 上拉 + `MI_02`/`MI_03` 持续 IN 轮询与 3s KeepAlive 握手 |
| **8 扬声器与内置麦克风** | ✅ 已适配 | `08_elish-audio` + `adsp.*` + `cs35l41*` | ADSP PAS 启动（含预清理与冷启动自动重试）+ MI2S2 + 8× CS35L41 + WCD9380 (`SWR2` + `TXMACRO` + `TX_CODEC_DMA_TX_3`) |
| **三轴+光感传感器** | ✅ 已适配 | `09_elish-sensors` + `slpi.*` | SLPI PAS 启动（含重加载前旧状态清理）+ FastRPC + QMI SSC -> Windows HID Sensor Class（加速度/陀螺仪/磁力计/环境光） |
| **北斗 / GPS 定位** | ✅ 已适配 | `10_elish-gps` + `elish-gps.ps1` | QUP0 SE5 GENI UART @ 921600 -> `COMx`（默认关闭省电，支持脚本热启/热关/调试） |
| **USB-C 自动 5V OTG 供电** | ✅ 已适配 | `11_elish-otg` + `elish-otg.ps1` | 内核态轮询 PM8150B `TYPEC_MISC_STATUS`/`USBIN` 自动检测热插拔并控制 `CMD_OTG` (`0x1140`)，带防倒灌互锁与手动调试接口 |
| **后置闪光灯 / 手电筒** | ✅ 已适配 | `12_elish-torch` + `elish-torch.ps1` | SPMI 控制 PM8150L Flash LED (`0x05D3`)，支持开关/亮度调节 (`ROOT\ELISH_TORCH`) |
| **USB 外设与网络共享** | ✅ 已适配 | `13_elish-usb-inbox` | 收件箱 INF 绑定 Hub / U 盘 / USB HID / Android RNDIS & NCM |
| **设备管理器无感叹号** | ✅ 已适配 | `14_elish-null` | 空驱动匹配 45 个未使用的平台占位 ACPI ID |
| **PM8150 硬件 RTC 校时** | ✅ 已适配 | `15_elish-rtc` | 内核态读取 `PM8150` 硬件秒计数器并在开机时自动校准 UTC 时间，支持自动学习偏移量（零脚本） |
| **Adreno 650 解耦上电验证** | ✅ 已适配 | `16_elish-gpu` + `elish-gpu.ps1` | 保留 `qcpep.sys` 的独立上电、`GPU_CC_CX_GMU_CLK`、SMMU 校验与 `a650_zap` SCM 鉴权验证驱动 |
| **Adreno 650 WDDM 2.0** | 🔧 调试中 | `17_elish-rgpu` + `elish-gpu.ps1` | 完全解耦 `qcpep.sys` 的 WDDM 2.0 KMD (`elishrgpu.sys`) + Mesa Turnip/Zink/d3d10umd（默认 `DisplayEnable=0` Render-Only，桌面显示待修复 UMD 栈溢出） |

---

## 未适配 / 调试中模块与技术难点

| 硬件模块 | 当前状态 | 技术难点与阻塞原因 |
|---|---|---|
| **Adreno 650 WDDM 显示输出 (`17_elish-rgpu`)** | 🔧 调试中 | KMD 解耦上电、GMU 启动、SMMU 页表与 Render-Only (`DisplayEnable=0`) 已打通；开启 `DisplayEnable=1` 后，扩展模式会因与 `BasicDisplay` 共享 `0x9C000000` 帧缓冲闪屏，单屏模式在 `dwm.exe` 触发 `elishumd_arm64.dll+0xb787c` (`__chkstk`) 栈溢出，需重编 Mesa `d3d10umd`/Zink/Turnip 优化大栈帧。仓库已移除大体积二进制，清单见 `Platform\Drivers\17_elish-rgpu\README.md`。 |
| **侧边指纹 (`Goodix GF3626`)** | ⏸ 暂缓 | 指纹 SPI 位于 TrustZone，依赖 `QSEECom` SMC 调用与闭源 `gfenu` TA，且需实现 Windows Hello (WBDI/WBF) 适配器；错误的 SMC/TLMM 操作会触发系统硬重启。 |
| **前后摄像头** | ❌ 未适配 | Windows ARM64 缺少 SM8250 CamSS / ISP / 图像传感器内核驱动框架。 |

---

## 已知问题与注意事项

各模块在日常使用中的已知限制、固件依赖与避坑说明（包括 `SimpleFB` 自动息屏黑屏规避、电源键锁屏用法、音频/传感器初始化时序、Wi-Fi MAC 固定、OTG/GPS/GPU 开关及测试签名时间校验等），请统一查阅：

- [驱动已知问题与使用注意事项](Platform/Drivers/README.md#已知问题与使用注意事项)

---

## 版权与致谢

- [scx110a/xiaomi-elish-driver-pack](https://github.com/scx110a/xiaomi-elish-driver-pack)
- [luckyle7749/elish-alarm](https://github.com/luckyle7749/elish-alarm)
- [nishant713/woa-pipa-v2](https://github.com/nishant713/woa-pipa-v2)
- [sjkxciuciu/WOA-AT-ELISH](https://github.com/sjkxciuciu/WOA-AT-ELISH)
- [Project-Aloha](https://github.com/Project-Aloha)

- 本仓库自研 WDK 驱动源码遵循对应开源协议发布；
- `Platform\Extensions\Firmware\`、`Platform\Drivers\03_WLAN_QCA6390\` 与 `Platform\Kona\` 中的原厂固件与预编译驱动版权均归 **Qualcomm Technologies, Inc.**、**Cirrus Logic, Inc.**、**Novatek Microelectronics Corp.** 与 **Xiaomi Corporation** 等各自上游厂商所有。
