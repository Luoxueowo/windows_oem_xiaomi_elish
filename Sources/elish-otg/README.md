# elish-otg — Xiaomi Pad 5 Pro USB-C 5V OTG 供电控制驱动

## 1. 概述
本驱动为 WDM 内核服务驱动（配合 `Platform\Extensions\Scripts\elish-otg.ps1` 使用），用于手动开启或关闭小米平板 5 Pro Type-C 接口的 5V OTG 反向供电，适合外接 U 盘、读卡器等无独立供电的外设。

## 2. 硬件拓扑
- **设备对象**：`\Device\ElishOtg` / `\DosDevices\ElishOtg`
- **SPMI 总线**：PMIC Arbiter v5（Core `0x0C440000`、Channels `0x0C600000`、Observer `0x0E600000`）
- **目标寄存器**：PM8150B (`SID 2`) `CMD_OTG (0x1140)` 与 `USBIN_STS (0x1310)`

## 3. 实现原理
通过 `PMIC_ARB_OP_EXT_WRITEL (0)` 向 PM8150B `0x1140` 写入 `0x01`/`0x00` 开关 OTG 5V 升压输出；在开启前强制检查 `USBIN_STS (0x1310)` bit 4，若检测到外部充电器已插入则拒绝开启并返回 `STATUS_DEVICE_BUSY`，防止电源倒灌冲突。

## 4. 日志路径与调试方法
- **状态查询与开关命令**（平板端）：
  ```powershell
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-otg.ps1" status
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-otg.ps1" on
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-otg.ps1" off
  ```

## 5. 已知问题与注意事项
- 每次插入无源 USB 设备前需手动开启 OTG（或拔插时注意充电器互锁）；连接带独立供电的扩展坞通常无需手动开启。

## 6. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-otg; msbuild elish-otg.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=false; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elish-otg.sys
```

## 7. 平板端远程安装示例
```powershell
Copy-Item "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-otg\ARM64\Release\elish-otg.sys" C:\Windows\System32\drivers\elish-otg.sys -Force; sc.exe create elish-otg type= kernel start= demand binPath= "\SystemRoot\System32\drivers\elish-otg.sys"; sc.exe start elish-otg
```

## 特别使用说明与安全警告（必读）

1. **严禁在连接充电器时强行开启 OTG**：
   `elish-otg.sys` 内置了硬件安全互锁：在执行 `on` 之前会自动读取 `PM8150B` 的 `USBIN_INT_RT_STS (0x1310)`，若检测到外部充电器已接入（`USBIN=1`），会直接拒绝开启并返回提示，防止 5V 倒灌。
2. **标准操作顺序**：
   - **使用无源外设**：拔掉充电器 → 插入无源 U 盘 / 鼠标 / 扩展坞 → 管理员运行 `.\elish-otg.ps1 on` → 使用完毕后运行 `.\elish-otg.ps1 off` 再拔出或插充电器。
   - **插充电器前务必先关**：虽然一般硬件有隔离保护，但养成「用完外设即运行 `.\elish-otg.ps1 off`」的习惯可避免影响正常充电握手。
3. **配合 UEFI 使用**：
   本工具仅负责打开 `PM8150B` 的 5V VBUS 升压输出；USB0 控制器（`0x0A600000`）需要已由 UEFI 在 `ExitBootServices` 阶段切换为 Host UTMI 模式。
4. **耗电提示**：
   开启 5V OTG 后 PMIC 升压电路会持续工作，不使用外设时请及时执行 `.\elish-otg.ps1 off`。
