# elish-usb-inbox — USB 主机收件箱驱动绑定 (Hub / 存储 / HID / Android USB 网络共享)

## 1. 概述
本模块针对部分精简版或定制版 Windows 11 ARM64 系统镜像缺少 `USB\*` 通用类 ID 的 DriverDatabase 索引，导致插入 U 盘、USB 键鼠或连接手机开启 USB 网络共享（RNDIS / NCM）时无法自动匹配系统内置驱动。

本目录通过 `Include` / `Needs` 直接调用 Windows 系统内置（Inbox）驱动节，实现即插即用。

## 2. 包含的 INF 与匹配硬件 ID
- **`elishusb.inf`**（引用 `usbhub3.inf`、`usb.inf`、`usbstor.inf`）：
  - `USB\ROOT_HUB30`、`USB\USB30_HUB`、`USB\USB20_HUB`、`USB\Class_09`（USB Hub）
  - `USB\COMPOSITE`（USB 复合设备）
  - `USB\Class_08&SubClass_02/05/06/08&Prot_50/52`（USB 大容量存储 / U 盘）
- **`elishhid.inf`**（引用 `input.inf`）：
  - `USB\Class_03&SubClass_01`、`USB\Class_03`（外接 USB HID 键盘 / 鼠标 / 手柄）
- **`elishnet.inf`**（引用 `netrndis.inf`、`usbncm.inf`）：
  - `USB\MS_COMP_RNDIS`、`USB\Class_E0&SubClass_01&Prot_03`、`USB\Class_EF&SubClass_04&Prot_01`（Android USB RNDIS 网络共享）
  - `USB\Class_02&SubClass_0d&Prot_00`（USB NCM 网络共享）

## 3. 签名与打包说明（为什么使用 `makecat` 而非 `inf2cat`）
- WDK 的 `inf2cat.exe` 会强制执行 WHQL 规则 `B2.6.4.9`，拒绝为包含 `USB\Class_*` 兼容 ID 的第三方 INF 生成 `.cat` 目录；
- 因此 `Install\build-all.ps1` 在构建 `11_elish-usb-inbox` 时，会自动将三个 INF 拆分到独立子目录（`elishusb\`、`elishhid\`、`elishnet\`），使用 WDK 自带的 `makecat.exe` 分别为每个 INF 生成独立的 SHA256 `.cat` 文件并用测试证书签名。

## 4. 注意事项（同类机型移植参考）
- 本模块不依赖特定主板硬件寄存器，任何 Windows 11 ARM64 移植机型（如 SM8150 / SM8250 / SM8350 等）在开启 USB Host 模式后均可直接复用；
- 必须配合测试签名模式（`testsigning on`）与导入编译机证书 `ElishTestDriverCert.cer` 使用。
