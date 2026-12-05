# elish-backlight — Xiaomi Pad 5 Pro Backlight (KTZ8866)

## 1. 概述
本驱动通过 I2C（SPB）控制小米平板 5 Pro (`elish`) 的 **Kinetic KTZ8866** 屏幕背光驱动芯片，支持 Windows 11 系统亮度控制、`\\.\ElishBacklight` 自定义 IOCTL 动态调光（配合 `Platform\Extensions\Scripts\elish-brightness.ps1`）、开机默认亮度持久化（`BootLevel`），并通过注册 `GUID_CONSOLE_DISPLAY_STATE` 回调实现系统息屏/亮屏时自动开关背光。

## 2. 硬件拓扑
- **ACPI 节点**：`ACPI\ELIS8866`（由 `Mu-Silicium\Silicium-ACPI\Platforms\Xiaomi\elish\DSDT.aml` 提供）
- **I2C 总线**：`elish` `i2c11`（`\_SB.IC10`，QUP1 SE3 `@0xA8C000`），7 位从机地址 `0x11`
- **设备对象**：`\DosDevices\ElishBacklight`（用户态通过 `\\.\ElishBacklight` 访问）
- **核心寄存器**：
  - `KTZ_DEVICE_ID (0x01)`：芯片 ID 校验（bits `[5:3] == 4`）
  - `KTZ_BRT_LSB (0x04)` / `KTZ_BRT_MSB (0x05)`：11 位背光亮度值（`0..2047`，驱动默认安全下限 `MinLevel = 50`）
  - `KTZ_BL_EN (0x08)`：bit 6 (`0x40`) 为背光输出总使能（`BL_EN`）

## 3. 实现原理
1. **SPB 初始化与持久化亮度**：驱动启动后打开 `I2C` SPB 目标并校验 `KTZ_DEVICE_ID`，读取设备参数中的 `BootLevel` / `Brightness` 恢复默认亮度。
2. **IOCTL 与脚本控制**：暴露 `IOCTL_ELISHBL_GET_INFO` (`0x8A112400`)、`IOCTL_ELISHBL_SET_LEVEL` (`0x8A112404`)、`IOCTL_ELISHBL_READ_REG` (`0x8A112408`) 与 `IOCTL_ELISHBL_SET_POWER` (`0x8A11240C`)，供 `elish-brightness.ps1` 查询状态（`state` 位掩码：`0x01=SPB_OK`、`0x10=DISPCTL`、`0x80=BLANKED`、`0x100=BL_EN`、`0x08=CHIP_OK`）及实时调节亮度/开关背光。
3. **显示状态联动**：通过 `PoRegisterPowerSettingCallback` 监听 `GUID_CONSOLE_DISPLAY_STATE`；当系统通知显示器关闭（`on == 0`）时保存当前 `BL_EN` 与亮度寄存器并将输出清零（置位 `blanked = TRUE`）；当系统通知显示器开启（`on != 0`）时恢复此前保存的背光配置。

## 4. 日志路径与调试方法
- **内核日志**：通过 `DebugView`（开启 *Capture Kernel*）查看 `elishbl:` 前缀日志（如 `display off -> backlight off`、`display on -> backlight restored`）。
- **状态查询与调光命令**（平板端管理员 PowerShell）：
  ```powershell
  # 查看当前亮度、寄存器状态与 state 标志位
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-brightness.ps1"

  # 设置 60% 亮度 / 单独开关背光（不触发系统 Display Off）
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-brightness.ps1" -Percent 60
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-brightness.ps1" -Off
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-brightness.ps1" -On

  # 启动系统托盘亮度滑块
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-brightness.ps1" -Tray
  ```

## 5. 已知问题与注意事项（现状、问题与解法）
- **需配合 `DSDT.aml`**：依赖 `Mu-Silicium/` 中的 `DSDT.aml`（包含 `ACPI\ELIS8866` 节点与 `i2c11` 重映射）。
- **息屏 / 现代待机 / 远程桌面 (RDP) 断开后无法按电源键唤醒屏幕**：
  - **现状与问题**：平板当前使用 UEFI `SimpleFB`（`Microsoft Basic Display Driver`），缺少高通原厂 WDDM GPU/MIPI DSI 显示驱动。一旦系统进入息屏/现代待机，或使用工作 PC 远程桌面 (RDP) 接管会话导致本地控制台触发 `GUID_CONSOLE_DISPLAY_STATE = 0`（`elish-brightness.ps1` 会显示 `state=0x91` 或 `0x191`，其中 `0x80` 位 `BLANKED` 置位），即便外接键盘大小写灯仍可切换、或用 `-Percent 60` 重新点亮 `BL_EN (0x100)`，Windows 侧的 `BasicDisplay` 往往也无法重新初始化 MIPI DSI 面板输出，表现为**按电源键/断开 RDP 后本地屏幕仍黑屏**。
  - **解法与规避**：
    1. **禁用自动息屏与睡眠**（防止无意间触发 `SimpleFB` 息屏黑屏）：
       ```powershell
       powercfg /change monitor-timeout-ac 0
       powercfg /change monitor-timeout-dc 0
       powercfg /change standby-timeout-ac 0
       powercfg /change standby-timeout-dc 0
       ```
    2. **用“关闭背光”替代“系统息屏”**：平时在平板本地如需临时黑屏省电，优先使用 `elish-brightness.ps1 -Off` / `-On` 仅关闭 `KTZ8866` 背光（不会触发 `Display Off` 断流，可随时秒恢复）。
    3. **RDP 使用后切回本地**：若工作 PC 远程桌面已接管过会话且断开后本地仍黑屏，直接通过 RDP/命令行重启平板恢复 UEFI `SimpleFB` 初始显示管线最为稳妥。
- **「系统 → 电源和电池 → 按键控件」无“按电源键锁屏”选项**：
  - 属于 Windows 11 在无传统 S3 睡眠的 Modern Standby (`S0ix`) 设备上的正常 UI 表现（`DSDT.aml` 使用 `BTNS / ACPI0011` 通用按键阵列），短按电源键在本地控制台下默认直接执行熄屏锁屏，无需在设置中额外配置。

## 6. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-backlight; msbuild elishbl.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; Copy-Item ARM64\Release\elishbl.sys ARM64\Release\elishbl\ -Force; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elishbl\elishbl.cat
```

## 7. 平板端远程安装示例
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-backlight\ARM64\Release\elishbl\elishbl.inf" /install
```
