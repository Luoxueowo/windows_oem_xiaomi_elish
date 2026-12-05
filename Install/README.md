# 小米平板 5 Pro Windows 11 ARM64 完整编译与安装教程

## 第一部分：准备工作

1. **硬件与环境**：
   - 小米平板 5 Pro (Wi-Fi 版 `M2105K81AC`)，已解锁 Bootloader；
   - 一台 Windows 电脑，已安装 Visual Studio + WDK (`10.0.28000.0` 或兼容版本，ARM64 组件)；
   - 原厂固件（`adsp.*`、`slpi.*`、`htbtfw20.tlv`、`htnv20.bin`、`sns_reg.conf` 等）以及 `Platform\Kona\` 平台通用驱动（`01..16`）。

---

## (可选)第二部分：电脑端一键编译并签名全部驱动

注意：请自行安装编译环境

将本仓库解压到 `C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish`，以管理员身份运行 PowerShell：

```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Install; .\build-all.ps1
```

脚本会自动进入 `Sources\` 下的每一个驱动源码目录执行 `msbuild` 编译、签名（含 `.sys` 嵌入签名与 `.cat` 签名），自动导出测试签名证书 `Platform\Drivers\ElishTestDriverCert.cer`，并将最终可安装驱动按 `01..13` 优先级输出到 `Platform\Drivers\`（同时保留已内置专属固件的 `03_WLAN_QCA6390`）。

---

## 第三部分：平板端 Windows 11 全新安装

- 鉴于当前核心GPU驱动尚未实现，暂不提供完整安装教程。

- 勇于尝鲜，可以参考其他型号安装教程尝试（驱动直接注入本项目完整驱动即可，esp分区建议分配2GB，最小1GB，后续安装教程会基于PE自动注入全部驱动）

---

## 第四部分：平板端一键安装驱动（防中途强行重启）

通过远程桌面或本地终端在平板管理员 PowerShell 中运行：

```powershell
powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Install\install-all.ps1"
```

- 脚本会依次完成：导入 `ElishTestDriverCert.cer` -> 复制固件 -> 按 `01..16` 安装 `Kona` 驱动 -> 按 `01..14` 安装小米平板 5 Pro 专属驱动（含 `03_WLAN_QCA6390`） -> 创建 `ROOT\ELISH_GPS` -> 注册 `11_elish-otg` -> 创建 `ROOT\ELISH_TORCH` -> 注册音频修复任务。
- **防无限重启机制**：安装过程中若遇到需要重启的驱动（如 `01_elish-pep`），脚本会推迟重启并继续安装全部剩余驱动，直到所有驱动都安装完毕后再在末尾统一提示重启一次。
- 如仅想将驱动写入 DriverStore 而不立即触发设备重启，可追加 `-StageOnly` 参数，全部完成后重启一次即可生效。

### Wi-Fi 固定 MAC 地址设置（可选）

如果遇到随机 MAC 导致无法连接路由器，可在平板管理员 PowerShell 中固定无线网卡 MAC：

```powershell
Set-NetAdapterAdvancedProperty -Name "WLAN" -RegistryKeyword "NetworkAddress" -RegistryValue "021122334455"
```
