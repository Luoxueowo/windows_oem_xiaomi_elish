# elish-rtc — Xiaomi Pad 5 Pro PM8150 内核自动时间同步驱动

## 1. 概述
本驱动为 WDM 内核系统服务驱动（`start= system`），完全在内核态通过 SPMI 读取高通 `PM8150 (SID 0)` 的硬件实时时钟秒计数器，解决平板断网重启或冷启动后系统日期重置的问题，**无需任何 PowerShell 脚本或 Windows 计划任务**。

## 2. 硬件与实现原理
- **SPMI 总线**：PMIC Arbiter v5（Core `0x0C440000`、Observer `0x0E600000`）
- **目标寄存器**：`PM8150 (SID 0)` `RTC_CTRL (0x6046)` bit 7、`RTC_READ (0x6048..0x604B)` 32 位小端秒计数器
- **开机校时（`DriverEntry`）**：读取注册表 `HKLM\SYSTEM\CurrentControlSet\Services\elish-rtc\Parameters\RtcOffset`（`REG_QWORD`）与 `PM8150` 硬件秒数，计算当前真实 UTC 时间并调用 `ZwSetSystemTime` 立即校准系统时间。
- **自动学习偏移（零脚本）**：注册内核回调 `\Callback\SetSystemTime` 与关机通知 `IoRegisterShutdownNotification`。每当 Windows 自动联网 NTP 校时、手动修改时间或正常关机/重启时，自动计算 `当前 Unix 秒数 - PM8150 秒数` 写回注册表 `RtcOffset`。
- **配合 UEFI**：也可配合 `Mu-Silicium` 中的 `ElishClockDxe` 在 UEFI 启动阶段同步日期。

## 3. 编译与安装
`Install\build-all.ps1` 会自动编译并签名输出到 `Platform\Drivers\15_elish-rtc\elish-rtc.sys`，`Install\install-all.ps1` 会自动复制并注册为 `start= system` 内核服务。

单独编译：
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-rtc
msbuild elish-rtc.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=false
signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elish-rtc.sys
```
