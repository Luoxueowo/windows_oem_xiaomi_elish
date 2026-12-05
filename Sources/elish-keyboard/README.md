# elish-keyboard — Xiaomi Pad 5 Pro Magnetic Keyboard Filter (Windows ARM64)

## 1. 项目概述

`elish-keyboard` 是用于小米官方磁吸键盘 Windows ARM64 KMDF HID 下层过滤驱动项目，面向 **Xiaomi Pad 5 Pro（Elish）磁吸键盘**相关的 Nanosic USB HID 接口。

本项目主要沿用官方过滤驱动的处理方式：在 HID 内部设备控制请求向下转发完成后，检查 USB URB 控制传输缓冲区；当缓冲区长度为 `0x104` 且 `buffer[3] == 0x05` 时，将该字节改为 `0x04`。原始项目 README 将此描述为把 HID 报告中的 `Touch Pad` Usage 替换为 `Touch Screen` Usage，以规避 Windows 版本 `22621` 及之后版本上的相关蓝屏问题。

## 2. 项目结构

```text
elish-keyboard/
├── Device.c
├── Device.h
├── Driver.c
├── Driver.h
├── Queue.c
├── Queue.h
├── Public.h
├── Trace.h
├── elish-keyboard.inf
├── elish-keyboard.sln
├── elish-keyboard.vcxproj
├── elish-keyboard.vcxproj.filters
├── .gitattributes
└── .gitignore
```

## 3. 驱动实现说明

- **驱动框架**：KMDF（Kernel-Mode Driver Framework）。
- **驱动类型**：HID/USB 设备下层过滤驱动。
- **目标架构**：Windows ARM64。
- **设备匹配**：INF 当前沿用官方源码中的硬件 ID：`USB\VID_3206&PID_3FFC&MI_01`。
- **过滤逻辑**：`Device.c` 中的 `OnInternalDeviceControl` 将内部设备控制请求转发至下层设备；`OnRequestCompletionRoutine` 在请求完成后检查 URB 控制传输缓冲区，并按上述条件修改一个 Usage 字节。

### HID USB 系统驱动关联

本驱动作为 USB HID 设备的下层过滤驱动，不在本 INF 中重复声明或复制 Windows 自带的 `HidUsb.sys`。安装节通过 `input.inf` 的 `HID_Inst.NT`、`HID_Inst.NT.HW` 和 `HID_Inst.NT.Services` 引入系统 HID USB 安装配置；本驱动只注册自己的 `elish-keyboard` 服务，并通过 `LowerFilters` 挂接到目标设备。这样既保留系统 HID USB 功能驱动，也避免直接声明系统文件路径导致 InfVerif 2084，同时为设备安装节提供系统 HID 功能驱动的关联服务。

## 4. 编译环境

需要 Windows 11 x64 主机，以及与目标 Windows ARM64 系统匹配的：

- Windows SDK
- Windows Driver Kit（WDK）
- MSBuild / Visual C++ Build Tools（可使用独立 Build Tools，不要求安装完整 Visual Studio IDE）

## 5. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-keyboard; msbuild elish-keyboard.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; Copy-Item ARM64\Release\elish-keyboard.sys ARM64\Release\elish-keyboard\ -Force; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elish-keyboard\elish-keyboard.cat
```

## 6. 平板端远程安装示例
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-keyboard\ARM64\Release\elish-keyboard\elish-keyboard.inf" /install
```

## . 参考

- 原始项目：小米官方磁吸键盘 Windows 驱动源码
- [NabuNanosicFilter](https://github.com/Project-Aloha/NabuNanosicFilter)
