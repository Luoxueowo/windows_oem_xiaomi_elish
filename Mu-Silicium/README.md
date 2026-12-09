# 小米平板 5 Pro Wi-Fi 版 (`elish`) — Project Silicium (`Mu-Silicium`) UEFI 移植

基于 [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) 构建的 **小米平板 5 Pro Wi-Fi 版 (`elish`，`M2105K81AC`，高通 SM8250-AC / 骁龙 870)** UEFI 固件支持包。

## 功能与状态

- **存储 (UFS)**：`UFSDxe`，启用 `EnableUfsIOC = 1` 并配置 SM8250-AC 内存映射（`L17A`/`L6A` 供电轨）。
- **显示**：UEFI GOP SimpleFB（`1600x2560`，32bpp）。
- **硬件按键 (`Library/KeypadDeviceLib`)**：纯 C 编写的开源 SPMI PMIC Arbiter v5 驱动，读取 PM8150 PON（`0x008`：电源键 = `Enter`，音量减 = `Down`）和 PM8150 GPIO6（`0x0C5`：音量加 = `Up`）。在 Silicium 标志出现时按住 **音量加** 可打开启动管理器 (Boot Manager)。
- **USB 主机与大容量存储**：`XhciDxe`、`UsbKbDxe`、`UsbMassStorageDxe`、`UsbfnDwc3Dxe`、`UsbInitDxe`、`UsbDeviceDxe`、`UsbMsdDxe`（在启动管理器中支持 `UEFI MassStorage` 模式）。
- **传感器**：`AdcDxe`、`TsensDxe`。
- **PCIe0 (`Drivers/PcieInitDxe`)**：初始化 SM8250 PCIe0 RC + QMP PHY + QCA6390（`WLAN_EN` GPIO20、`BT_EN` GPIO21、`PERST#` GPIO79、`CLKREQ#` GPIO80、`WAKE#` GPIO81），并在 `0x60000000` 处安装 `MCFG`。
- **Windows 11 ARM64 ACPI (`Silicium-ACPI/Platforms/Xiaomi/elish/DSDT.aml`)**：预打补丁的 SM8250 Kona-ID (`QCOM25xx`) DSDT，包含：
  - `GIO0` `_UID = 1`
  - `UFS0` 供电轨 `L17A` / `L6A`，并在 `SCM0` 上设置 `_DEP`
  - `PEP0` `_CRS` RSC DRV2 (`0x18220000`) + AOP MSGRAM (`0x0C300000`)
  - QUP 重映射：`SPI4`（`0x990000`，触摸屏）、`I2C11`（`0xA8C000`，`KTZ8866` 背光 `ELIS8866`）、`I2C15`（`0x884000`，`FSA4480@0x42`）
  - `\_SB.TP01`（位于 `\_SB.SPI4` 上的 `ACPI\NTTS3652`，频率 9.6 MHz，`GpioInt` GPIO 39），用于 Novatek `NT36523` SPI 触摸屏
  - `\_SB.WPWR`（`ELIS6390`），用于 QCA6390 Wi-Fi/蓝牙电源及 UART6

## 目录结构

- `Resources/Configs/elish.toml`：`Mu-Silicium` 设备配置。
- `Resources/DTBs/elish.dtb`：原版 `elish` DTB设备树二进制文件 (仅供驱动实现参考)。
- `Platforms/Xiaomi/elishPkg/elish.dsc`、`elish.fdf`、`DeviceBuild.py`：平台构建定义文件。
- `Platforms/Xiaomi/elishPkg/Include/`：`APRIORI.inc`、`DXE.inc`、`RAW.inc`（已禁用不兼容的 `PIL*`/`SPSS*`/`LimitsDxe`/`QcomChargerDxeLA`）。
- `Platforms/Xiaomi/elishPkg/Library/`：`MemoryMapLib`（包含 `GCC`、`PCIE_0_PARF_PHY`、`PCIE_0_AXI`、`QTEE`/`TZApps`/`CPU Vectors`）、`ConfigurationMapLib`、`KeypadDeviceLib`。
- `Platforms/Xiaomi/elishPkg/Drivers/PcieInitDxe/`：PCIe0 启动 (bring-up) DXE 驱动。
- `Silicium-ACPI/Platforms/Xiaomi/elish/`：独立的 `elish` ACPI 表（`DSDT.aml`、`AcpiTables.inf` 以及 `make_elish_k.py` 生成脚本）。

## 编译说明 (Ubuntu 24.04 x64)

### 使用 GitHub Actions 手动编译

1. 打开 **Actions → elish UEFI · 构建与发布 → Run workflow**，选择要构建的分支和配置：`RELEASE`（默认）或 `DEBUG`。
2. 本次更新日志可留空；留空时发布页不显示「本次更新」。如需填写，多条更新用中文分号 `；` 分隔，例如：`修复启动菜单按键响应；更新设备安装说明`，发布时会逐条展示。
3. 可选填发布标签（如 `v1.2.0`）；留空时按构建配置、香港时间和运行编号生成。确认信息后点击 **Run workflow**。

构建阶段会检出 Mu-Silicium 及其子模块，应用本仓库的平台文件并生成镜像。发布阶段会再次验证 SHA-256，再创建 Release。运行摘要提供发布页链接；发布页包含手填日志、两个源码版本、构建记录、镜像大小、下载与校验说明。运行页面的 **Artifacts** 也保留同一组文件 30 天。

### 本地编译

```bash
git clone --recursive https://github.com/Project-Silicium/Mu-Silicium.git
cd Mu-Silicium
# 将本目录下所有文件解压到 Mu-Silicium 根目录
# Ubuntu 24.04 的工具链与 Python 依赖
sudo apt-get update
sudo apt-get install -y build-essential clang curl gcc-aarch64-linux-gnu gettext git gnupg lld llvm locales mono-devel nasm python3 python3-git python3-pip python3-venv uuid-dev
python3 -m pip install --break-system-packages -r pip-requirements.txt
python3 build_uefi.py -d elish -r RELEASE
```

输出的可启动镜像为 `Mu-elish.img`（可通过 `fastboot flash boot_a Mu-elish.img` 或 `fastboot flash boot_b Mu-elish.img` 刷入对应分区）。
