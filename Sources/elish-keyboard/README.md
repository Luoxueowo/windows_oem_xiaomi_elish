# elish-keyboard — Xiaomi Pad 5 Pro Magnetic Keyboard Filter (Windows ARM64)

## 1. 项目概述

`elish-keyboard` 是用于小米官方磁吸键盘 Windows ARM64 KMDF HID 下层过滤驱动项目，面向 **Xiaomi Pad 5 Pro（Elish）磁吸键盘**相关的 Nanosic USB HID 接口。

## 2. 实现原理
- **INF（`elish-keyboard.inf`）**：作为 `HidUsb` 下的 `LowerFilters` 附加到 `USB\VID_3206&PID_3FFC&MI_00..MI_03`，并设置 `SelectiveSuspendEnabled = 0` 和 `EnhancedPowerManagementEnabled = 0`。
- **GPIO 上拉（`D0Entry`）**：将 `LPASS LPI GPIO 9`（`0x033C9000`）设置为 `bias-pull-up`（`bits[1:0] = 3`）。
- **持续 IN 轮询（`MI_02` / `MI_03`）**：从 `SELECT_CONFIGURATION` / `SELECT_INTERFACE` 捕获 `InPipeHandle`（`EP 0x84` / `EP 0x85`），并在处于 `D0` 状态时保持一个异步中断 IN URB 挂起。
- **静默保活（`MI_02`）**：捕获 `OutPipeHandle`（`EP 0x04`），并在配置完成后以及处于 `D0` 状态时每隔 `3000 ms` 发送 32 字节 MCU 查询包（`4E 31 80 38 A1 01 01 DA ...`）。

## 3. 编译环境

需要 Windows 11 x64 主机，以及与目标 Windows ARM64 系统匹配的：

- Windows SDK
- Windows Driver Kit（WDK）
- MSBuild / Visual C++ Build Tools（可使用独立 Build Tools，不要求安装完整 Visual Studio IDE）

## 4. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-keyboard; msbuild elish-keyboard.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; Copy-Item ARM64\Release\elish-keyboard.sys ARM64\Release\elish-keyboard\ -Force; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elish-keyboard\elish-keyboard.cat
```

## 5. 平板端远程安装示例
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-keyboard\ARM64\Release\elish-keyboard\elish-keyboard.inf" /install
```
