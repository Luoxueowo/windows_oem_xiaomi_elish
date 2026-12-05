# elish-backlight — Xiaomi Pad 5 Pro Backlight (KTZ8866)

## 1. 概述
本驱动通过 I2C 控制小米平板 5 Pro 的 **KTZ8866** 屏幕背光驱动芯片，支持 Windows 11 系统亮度滑块平滑调光。

## 2. 硬件拓扑
- **ACPI 节点**：`ACPI\ELIS8866`
- **硬件芯片**：Kinetic KTZ8866（I2C 地址 `0x11`），控制双通道 WLED 背光亮度寄存器

## 3. 实现原理
响应 Windows `GUID_DEVINTERFACE_DISPLAY_ADAPTER` / `IOCTL_VIDEO_*_BRIGHTNESS` 接口，将系统的 `0–100%` 亮度百分比映射为 KTZ8866 的 11 位亮度值并通过 I2C 写入硬件寄存器。

## 4. 日志路径与调试方法
- **内核日志**：通过 `DebugView` 查看 `elishbl:` 前缀日志。
- **验证命令**：
  ```powershell
  (Get-WmiObject -Namespace root\wmi -Class WmiMonitorBrightness).CurrentBrightness
  ```

## 5. 已知问题与注意事项
- 需配合 `Mu-Silicium/` 中的 `DSDT.aml`（包含 `ACPI\ELIS8866` 节点）使用。

## 6. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-backlight; msbuild elishbl.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; Copy-Item ARM64\Release\elishbl.sys ARM64\Release\elishbl\ -Force; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elishbl\elishbl.cat
```

## 7. 平板端远程安装示例
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-backlight\ARM64\Release\elishbl\elishbl.inf" /install
```
