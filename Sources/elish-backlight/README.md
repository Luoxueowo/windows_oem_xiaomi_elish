# elish-backlight — Xiaomi Pad 5 Pro Backlight & Power-Key Lock (KTZ8866)

## 1. 概述
本驱动通过 I2C（SPB）控制小米平板 5 Pro (`elish`) 的 **Kinetic KTZ8866** 屏幕背光驱动芯片，支持动态调光（`\\.\ElishBacklight`）、开机默认亮度持久化（`BootLevel`）、`GUID_CONSOLE_DISPLAY_STATE` 回调，以及**内核级电源键短按息屏/亮屏与自动锁屏联动**（无需任何用户态常驻脚本）。

## 2. 硬件拓扑
- **ACPI 节点**：`ACPI\ELIS8866`（由 `Mu-Silicium\Silicium-ACPI\Platforms\Xiaomi\elish\DSDT.aml` 提供）
- **I2C 总线**：`elish` `i2c11`（`\_SB.IC10`，QUP1 SE3 `@0xA8C000`），7 位从机地址 `0x11`
- **电源键监控**：SPMI PMIC Arbiter v5 EE0 只读通道（Core `0x0C440000` / Observer `0x0E600000`），读取 PM8150 `PON`（`PPID 0x008`）`PON_RT_STS (0x10)` bit 0（`KPDPWR_N_SET`）
- **虚拟键盘锁屏**：通过 `VHF`（`LowerFilters = "vhf"`）注册标准 8 字节 HID 引导键盘，内核态直接注入 `Win + L`
- **设备对象**：`\DosDevices\ElishBacklight`（用户态通过 `\\.\ElishBacklight` 访问）
- **核心寄存器**：
  - `KTZ_DEVICE_ID (0x01)`：芯片 ID 校验（bits `[5:3] == 4`）
  - `KTZ_BRT_LSB (0x04)` / `KTZ_BRT_MSB (0x05)`：11 位背光亮度值（`0..2047`，驱动默认安全下限 `MinLevel = 50`）
  - `KTZ_BL_EN (0x08)`：bit 6 (`0x40`) 为背光输出总使能（`BL_EN`）

## 3. 实现原理
1. **SPB 初始化与持久化亮度**：驱动启动后打开 `I2C` SPB 目标并校验 `KTZ_DEVICE_ID`，读取设备参数中的 `BootLevel` / `Brightness` 恢复默认亮度。
2. **电源键短按息屏/亮屏 + 内核态 `Win + L` 锁屏**：
   - `KtzPwrTimer`（40 ms 周期）以 1 次只读 MMIO 读取 `PON_RT_STS`，识别 **120 ms–1200 ms 短按释放**（忽略 >1.2 s 长按强关机，280 ms 防抖）。
   - 当前亮屏时短按：驱动在内核态直接关闭 KTZ8866 `BL_EN`（不触发会导致 `SimpleFB` 死锁的 `Display Off`），并立即通过 `VhfReadReportSubmit` 注入 `Win + L` 触发系统锁屏。
   - 当前息屏时短按：驱动直接恢复 KTZ8866 `BL_EN` 与亮度寄存器，秒亮显示锁屏界面。
     现在的行为：
     - **默认关闭**，且关闭时连 PMIC 都不再轮询（40 ms 周期定时器不启动），不会有任何路径触发；
     - 电平必须连续 **3 次采样（120 ms）** 稳定才计为一次按下，单次毛刺不再被当成短按；
     - 需要时用 `IOCTL_ELISHBL_SET_PWRKEY` 打开（运行期生效，不写注册表，重启即回到关闭）；
     - `IOCTL_ELISHBL_READ_PON` 可读回 `PON_RT_STS` 原始值，用于确认该 PMIC 上电源键各状态位的
       定义（空闲时本机读到 `0x04`），等确认后再决定是否长期开启该功能。
3. **IOCTL 与脚本控制**：暴露 `IOCTL_ELISHBL_GET_INFO` (`0x8A112400`)、`IOCTL_ELISHBL_SET_LEVEL` (`0x8A112404`)、`IOCTL_ELISHBL_READ_REG` (`0x8A112408`)、`IOCTL_ELISHBL_SET_POWER` (`0x8A11240C`)、`IOCTL_ELISHBL_WAIT_PWRKEY` (`0x8A112410`)，以及 f673 新增的 `IOCTL_ELISHBL_SET_PWRKEY` (`0x8A112414`，入参 ULONG 0/1，出参为切换前的状态) 与 `IOCTL_ELISHBL_READ_PON` (`0x8A112418`，出参为 `PON_RT_STS` 原始值)。`GET_INFO` 的 `State` 位新增 `ELISHBL_ST_PWRKEY_EN (0x400)` 表示短按动作当前是否启用。
4. **显示状态联动**：通过 `PoRegisterPowerSettingCallback` 监听 `GUID_CONSOLE_DISPLAY_STATE`；当系统通知显示器关闭（`on == 0`）时保存并关闭背光，开启时恢复。

## 4. 日志路径与调试方法
- **内核日志**：通过 `DebugView`（开启 *Capture Kernel*）查看 `elishbl:` 前缀日志（包含 `spmi ponApid=...`、`vhf keyboard init st=0x...` 与每次短按的 `pwrkey #N -> backlight off ... lock(Win+L)=0x...` / `backlight on`）。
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
- **建议关闭系统自动息屏/睡眠超时**：在 `BasicDisplay`（UEFI `SimpleFB`）环境下，若让系统自动触发 `GUID_CONSOLE_DISPLAY_STATE = 0`（而非按电源键关背光），`BasicDisplay` 无法重新初始化 MIPI DSI 面板，唤醒会黑屏；建议保持 `powercfg /change monitor-timeout-ac 0` 与 `monitor-timeout-dc 0`，日常统一使用**短按电源键**息屏锁屏与亮屏。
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
