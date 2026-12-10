# 小米平板 5 Pro Windows 11 ARM64 完整编译与安装教程

## 第一部分：准备工作

1. **硬件与环境**：
   - 小米平板 5 Pro (Wi-Fi 版 `M2105K81AC`)，已解锁 Bootloader；
   - 请先自行操作平板内置存储分区（务必谨慎细心操作，建议新增`esp`、`linux`、`win`这3个分区）
   - (要自行编译驱动)一台 Windows 电脑，已安装 Visual Studio + WDK (`10.0.28000.0` 或兼容版本，ARM64 组件)；
   - （不使用项目提供的）原厂固件（`adsp.*`、`slpi.*`、`htbtfw20.tlv`、`htnv20.bin`、`sns_reg.conf` 等）以及 `Platform\Kona\` 平台通用驱动（`01..16`）。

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

### 使用 GitHub Actions 发布驱动 ZIP（当前暂未正式发布打包，请直接下载项目压缩包）

在 **Actions → elish 驱动 · 构建与发布 → Run workflow** 选择要编译的分支。更新日志可留空，多条用 `；` 分隔；标签留空会生成独立的 `elish-drivers-…` 标签，不影响 UEFI 发布。

工作流在 `windows-2022` 上调用同一个 `build-all.ps1` 编译 `Release|ARM64` 并测试签名。成功后，从 **Releases** 下载 `elish-drivers-arm64.zip` 和同名 `.sha256` 校验文件。可用 `Get-FileHash .\elish-drivers-arm64.zip -Algorithm SHA256` 核对摘要。

ZIP 仅含 `Platform\Drivers\`（01–14 号设备驱动及公开证书）和 `Install\tools\elish_ca.reg`，不是完整安装包。按下文安装时，把这两处文件覆盖到**同版本的完整项目目录**，继续使用项目里的 Kona 驱动、固件和安装脚本。每次构建使用新的临时测试签名证书，不属于微软生产签名；不要沿用上一次发布的证书。工作流不需要配置私钥 Secret，也不会将私钥打入 ZIP。

---

## 第三部分：制作全自动装机 PE 并全新安装 Windows 11

本仓库在 `Install\tools\` 下提供了全自动 PE 注入脚本（`startnet.cmd`、`auto_elish.cmd`、`elish_ca.reg`、`unattend.xml`），可在全新安装 Windows 11 时自动完成**测试 CA 证书注入、基础启动驱动注入、固件复制、无人值守应答与 UEFI 引导修复**。

### 准备并注入文件到 WinPE（`boot.wim`）

* 推荐使用无内置驱动版本[WinPE](https://drive.google.com/drive/folders/1-k4LwTuVw48e3Es_CIKPNf68CA9HXYRb)
* 可在这里下载[Windows 11 arm64](https://arkt-7.github.io/woawin/)安装镜像
* 刷入最新版本UEFI [Mu-elish.img](https://github.com/lgs3137/windows_oem_xiaomi_elish/releases)引导

## Ubuntu（推荐）可刷入[Ubuntu CLI系统](https://github.com/lgs3137/xiaomi-elish-linux/releases)内置安装系统镜像工具包
* 确认你的`esp`分区挂载在`/boot`目录下，且剩余空间足够

```bash
# 创建 EFI 引导相关文件夹
sudo mkdir -p /boot/EFI/Microsoft/Boot /boot/Boot /boot/sources
```

### 1. 下载本项目并解压到 `/root`目录下, 如：`/root/windows_oem_xiaomi_elish`

### 2. 下载并解压提取[WinPE](https://drive.google.com/drive/folders/1-k4LwTuVw48e3Es_CIKPNf68CA9HXYRb)里`boot.wim`文件到 `/boot/sources` 目录下，如：`/boot/sources/boot.wim`

```bash
# 替换PE镜像启动脚本
sudo wimlib-imagex update /boot/sources/boot.wim 1 --command="add /root/windows_oem_xiaomi_elish/Install/tools/startnet.cmd /Windows/System32/startnet.cmd"

# 插入PE镜像注入驱动脚本
sudo wimlib-imagex update /boot/sources/boot.wim 1 --command="add /root/windows_oem_xiaomi_elish/Install/tools/auto_elish.cmd /Windows/System32/auto_elish.cmd"

# 删除PE镜像旧驱动目录
sudo wimlib-imagex update /boot/sources/boot.wim 1 --command="delete --recursive /windows_oem_xiaomi_elish" 2>/dev/null

# 插入PE镜像驱动目录
sudo wimlib-imagex update /boot/sources/boot.wim 1 --command="add /root/windows_oem_xiaomi_elish /windows_oem_xiaomi_elish"
```

### 3. 下载[Windows 11 arm64](https://arkt-7.github.io/woawin/)安装镜像esd或wim镜像文件到`/root`目录下，如：`/root/win11.26300.9974.esd`

* 确认平板的`win`分区路径，可执行 `fdisk -l /dev/sda` 查看，** 千万别搞错!千万别搞错!千万别搞错! **

* 确认win11镜像内的系统版本索引，可执行 `sudo wimlib-imagex info /root/win1126h2.esd` 查看，标准镜像一般有多个版本包含

### 4. 格式化win分区并释放Windows系统镜像
```bash
# 以 win11.26300.9974.esd 系统版本索引 2 为例、win 分区路径为 /dev/sda37

# 确保分区未挂载状态
sudo umount /dev/sda37 2>/dev/null

# 格式化 /dev/sda37 分区为NTFS格式，并命名为 Windows
sudo mkfs.ntfs -f -L Windows /dev/sda37

# 释放 win11.26300.9974.esd 镜像中索引 2 的系统版本到 /dev/sda37 分区
sudo wimlib-imagex apply /root/win11.26300.9974.esd 2 /dev/sda37
```

### 5. 创建系统引导
```bash
# 创建挂载目录
sudo mkdir -p /mnt/win

# 确保目录未被挂载
sudo umount /mnt/win 2>/dev/null || true

# 修复ntfs分区
sudo ntfsfix -d /dev/sda37

# 挂载 /dev/sda37 Windows系统分区到 /mnt/win 目录
sudo mount -t ntfs-3g /dev/sda37 /mnt/win || sudo mount -t ntfs3 /dev/sda37 /mnt/win

# 创建WinPE系统引导并卸载Windows系统分区
sudo cp -rf /mnt/win/Windows/Boot/EFI/bootmgfw.efi /boot/EFI/Microsoft/Boot/bootmgfw.efi
sudo cp -rf /mnt/win/Windows/Boot/DVD/EFI/BCD /boot/EFI/Microsoft/Boot/BCD
sudo cp -rf /mnt/win/Windows/Boot/DVD/EFI/boot.sdi /boot/Boot/boot.sdi
sudo cp -rf /mnt/win/Windows/Boot/EFI/zh-CN /boot/EFI/Microsoft/Boot/ 2>/dev/null
sync
sudo umount /mnt/win 2>/dev/null
```

### 6. 重启系统，选择Windows 11引导，会自动开始进入WinPE系统，执行自动注入驱动，并修复下次引导进Windows系统分区。初始化安装系统`准备就绪`完成后会自动重启。

## Windows（可选）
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

重启后，系统会通过 `unattend.xml` 自动跳过联网验证并登录内置 `Administrator` 进入桌面；随后会自动弹出命令行运行 `C:\windows_oem_xiaomi_elish\Install\install-all.ps1 -AutoRebootSeconds 30` 安装全部剩余驱动，安装完成后给出 **30 秒倒计时自动重启**（期间按任意键或 `Ctrl+C` 可取消）。

---

### Wi-Fi 固定 MAC 地址设置（可选）

如果遇到随机 MAC 导致无法连接路由器，可在平板管理员 PowerShell 中固定无线网卡 MAC：

```powershell
Set-NetAdapterAdvancedProperty -Name "WLAN" -RegistryKeyword "NetworkAddress" -RegistryValue "021122334455"
```
