# 小米平板 5 Pro Windows 11 ARM64 完整编译与安装教程

## 第一部分：准备工作

1. **硬件与环境**：
   - 小米平板 5 Pro (Wi-Fi 版 `M2105K81AC`)，已解锁 Bootloader；
   - 一台 Windows 电脑，已安装 Visual Studio + WDK (`10.0.28000.0` 或兼容版本，ARM64 组件)；
   - 原厂固件（`adsp.*`、`slpi.*`、`htbtfw20.tlv`、`htnv20.bin`、`sns_reg.conf` 等）以及 `Platform\Kona\` 平台通用驱动（`01..16`）。

---

## (跳过，则使用默认签名)第二部分：电脑端一键编译并签名全部驱动

注意：请自行安装编译环境

将本仓库解压到 `C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish`，以管理员身份运行 PowerShell：

```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Install
.\build-all.ps1
```

脚本会自动进入 `Sources\` 下的每一个驱动源码目录执行 `msbuild` 编译、签名（含 `.sys` 嵌入签名与 `.cat` 签名），自动重新生成并签名 `03_WLAN_QCA6390\qcwlan6800sc81.cat`（适配替换 `elish` 的 `bdwlan.*` 固件），导出测试签名证书 `Platform\Drivers\ElishTestDriverCert.cer`，并同步生成离线注册表文件 `Install\tools\elish_ca.reg`。

> 若跳过本部分，则默认直接使用仓库中已提供的预编译驱动、测试签名证书与 `Install\tools\elish_ca.reg`。

---

## 第三部分：制作全自动装机 PE 并全新安装 Windows 11

本仓库在 `Install\tools\` 下提供了全自动 PE 注入脚本（`startnet.cmd`、`auto_elish.cmd`、`elish_ca.reg`、`unattend.xml`），可在全新安装 Windows 11 时自动完成**测试 CA 证书注入、基础启动驱动注入、固件复制、无人值守应答与 UEFI 引导修复**。

### 1. 准备并注入文件到 WinPE（`boot.wim`）

在工作机以**管理员身份**打开 PowerShell / CMD（假设工作机上 `boot.wim` 位于 `D:\PE\boot.wim`，挂载目录为 `D:\PE\mount`）：

```bat
mkdir D:\PE\mount
dism /Mount-Wim /WimFile:D:\PE\boot.wim /index:1 /MountDir:D:\PE\mount
```

确认 `Install\tools\elish_ca.reg` 已生成后，执行以下复制操作：

1. 将 `Install\tools\startnet.cmd` 和 `Install\tools\auto_elish.cmd` 复制到 `D:\PE\mount\Windows\System32\`（覆盖原文件）。
2. 将整个 `windows_oem_xiaomi_elish` 项目文件夹复制到 PE 根目录 `D:\PE\mount\windows_oem_xiaomi_elish\`（确保包含 `Platform\` 和 `Install\tools\elish_ca.reg`、`Install\tools\unattend.xml`）。

保存并卸载 `boot.wim`：

```bat
dism /Unmount-Wim /MountDir:D:\PE\mount /Commit
```

### 2. 平板端分区并部署 Windows 11 镜像

1. **分区建议**：ESP 分区建议分配 **2GB**（最小 **1GB**），Windows 系统分区建议 **40GB+**。
2. 先在原有 PE 或系统下使用 Dism++ / `dism /Apply-Image` 将 Windows 11 ARM64 `install.wim` 释放到平板 Windows 分区。
3. 使用上面改造好的 `boot.wim` 启动平板进入 WinPE。

### 3. PE 自动注入与首次开机

进入改造后的 WinPE 后，`startnet.cmd` 会自动拉起 `auto_elish.cmd` 并按顺序执行：
1. 在 PE 中 `drvload` 加载 `Platform\Kona` 驱动以识别平板存储与分区；
2. 挂载目标盘 `Windows\System32\config\SOFTWARE`，导入 `Install\tools\elish_ca.reg`（离线注入测试签名根证书）；
3. 使用目标盘自带 `dism.exe` 离线导入最小启动安全集（`Platform\Kona`、`13_elish-usb-inbox`、`14_elish-null`），避免外设/过滤驱动在 OOBE 阶段触发早期蓝屏；
4. 复制 `Platform\Extensions\Firmware\System32_drivers\*` 到目标盘 `Windows\System32\drivers\`，自动复制 `Install\tools\unattend.xml` 到 `Windows\Panther\unattend.xml`，并将整个 `windows_oem_xiaomi_elish` 项目复制到目标系统盘根目录（`C:\windows_oem_xiaomi_elish`）；
5. 在离线注册表 `RunOnce` 中注册首次登录自动执行任务，并修复 ESP 分区 UEFI BCD（开启 `testsigning on`、`nointegritychecks on`、`bootlog yes`、`bootstatuspolicy ignoreallfailures`、`recoveryenabled no`），随后自动重启。

重启后，系统会通过 `unattend.xml` 自动跳过联网验证并登录内置 `Administrator` 进入桌面；随后会自动弹出命令行运行 `C:\windows_oem_xiaomi_elish\Install\install-all.ps1 -AutoRebootSeconds 60` 安装全部剩余驱动，安装完成后给出 **60 秒倒计时自动重启**（期间按任意键或 `Ctrl+C` 可取消）。

---

## 第四部分：平板端一键安装全部剩余驱动（防中途强行重启）

进入 Windows 11 桌面后，通过远程桌面或本地终端在平板管理员 PowerShell 中运行：

```powershell
powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Install\install-all.ps1"
```

- 脚本会依次完成：导入 `ElishTestDriverCert.cer` -> 复制固件 -> 按 `01..16` 安装 `Kona` 驱动 -> 按 `02..14` 安装小米平板 5 Pro 专属驱动（含 `03_WLAN_QCA6390`） -> 创建 `ROOT\ELISH_GPS` -> 注册 `11_elish-otg` -> 创建 `ROOT\ELISH_TORCH` -> 注册音频修复任务。
- **防无限重启机制**：安装过程中若遇到需要重启的驱动（如 `01_elish-pep` 或其他需重启生效的驱动），脚本会推迟重启并继续安装全部剩余驱动，直到所有驱动都安装完毕后再在末尾统一提示重启一次。
- 如仅想将驱动写入 DriverStore 而不立即触发设备重启，可追加 `-StageOnly` 参数，全部完成后重启一次即可生效。

### Wi-Fi 固定 MAC 地址设置（可选）

如果遇到随机 MAC 导致无法连接路由器，可在平板管理员 PowerShell 中固定无线网卡 MAC：

```powershell
Set-NetAdapterAdvancedProperty -Name "WLAN" -RegistryKeyword "NetworkAddress" -RegistryValue "021122334455"
```
